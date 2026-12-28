// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <limits>
#include <optional>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/scope_exit.h"
#include "module_common/log.h"
#include "yuzu_video_core/address_types.h"
#include <array>
#include <cstdint>
#include "video_settings.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/renderer_metal/metal_options.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/ir/transfer_command.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/renderer_metal/mtl_rasterizer.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_bindings.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"

namespace Metal {

using Tegra::Engines::Maxwell3D;
using VideoCommon::CacheType;

namespace {

/// Maxwell stores raw float/int/uint bits in command.color depending on the
/// target format. Every 32-bit int/uint fits losslessly in IEEE-754 double, which
/// Metal converts back to integer for integer attachments.
[[nodiscard]] std::array<double, 4> ConvertClearColor(
    const VideoCommon::IR::ClearCommand& command, VideoCore::Surface::PixelFormat format) {
    using VideoCore::Surface::IsPixelFormatInteger;
    using VideoCore::Surface::IsPixelFormatSignedInteger;

    std::array<double, 4> out{};
    if (!IsPixelFormatInteger(format)) {
        for (size_t i = 0; i < 4; ++i) {
            out[i] = static_cast<double>(command.color[i]);
        }
        return out;
    }
    if (IsPixelFormatSignedInteger(format)) {
        for (size_t i = 0; i < 4; ++i) {
            out[i] = static_cast<double>(std::bit_cast<int32_t>(command.color[i]));
        }
    } else {
        for (size_t i = 0; i < 4; ++i) {
            out[i] = static_cast<double>(std::bit_cast<uint32_t>(command.color[i]));
        }
    }
    return out;
}

} // Anonymous namespace

// ---------------------------------------------------------------------------
// RasterizerMetal
// ---------------------------------------------------------------------------

RasterizerMetal::RasterizerMetal(Tegra::GPU& gpu, Tegra::MaxwellDeviceMemoryManager& device_memory,
                                 const Device& device, MemoryAllocator& memory_allocator,
                                 StagingBufferPool& staging_pool, Scheduler& scheduler)
    : m_gpu{gpu}, m_device_memory{device_memory}, m_device{device},
      m_memory_allocator{memory_allocator}, m_scheduler{scheduler},
      m_staging_pool{staging_pool}, m_blit_image{device, scheduler},
      m_texture_cache_runtime{device, scheduler, memory_allocator, staging_pool, m_blit_image},
      m_texture_cache{m_texture_cache_runtime, device_memory},
      m_buffer_cache_runtime{device, memory_allocator, scheduler, staging_pool},
      m_buffer_cache{device_memory, m_buffer_cache_runtime, m_coherence_manager, m_coherence_mode},
      m_pipeline_cache{device_memory, device, scheduler, gpu.ShaderNotify()},
      m_argument_buffer{device, scheduler, staging_pool},
      m_transform_feedback{device, scheduler, memory_allocator},
      m_query_cache_runtime{this, device_memory, m_buffer_cache, device, scheduler, staging_pool},
      m_query_cache{gpu, *this, device_memory, m_query_cache_runtime},
      m_fence_manager{*this,          gpu,           m_texture_cache,
                      m_buffer_cache, m_query_cache, scheduler},
      m_accelerate_dma{m_buffer_cache, m_texture_cache, scheduler} {
    m_query_cache.SetCoherenceManager(&m_coherence_manager);
    m_query_cache_runtime.SetXfbCallbacks(
        [this](VideoCommon::QueryType type, uint32_t stream) -> uint64_t {
            ResolvePendingVtgXfbCounters(stream);
            if (type == VideoCommon::QueryType::StreamingByteCount) {
                return m_xfb_bytes[stream];
            }
            return m_xfb_primitives[stream];
        },
        [this](VideoCommon::QueryType type) {
            if (type == VideoCommon::QueryType::StreamingByteCount) {
                m_xfb_bytes.fill(0);
                ResetXfbGpuCounters(0xFu, /*reset_bytes=*/true, /*reset_primitives=*/false);
            } else {
                m_xfb_primitives.fill(0);
                ResetXfbGpuCounters(0xFu, /*reset_bytes=*/false, /*reset_primitives=*/true);
            }
        });
    ConnectCaches();
}

RasterizerMetal::~RasterizerMetal() {
    DisconnectCaches();
}

bool RasterizerMetal::UpdateRenderTargets(bool is_clear, const ClearAspects& aspects,
                                          const VideoCommon::IR::ClearCommand* clear) {
    if (maxwell3d == nullptr) {
        return false;
    }

    std::scoped_lock lock{m_texture_cache.mutex};
    if (maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets]) {
        ++m_rt_dirty_generation;
    }
    m_texture_cache.SynchronizeGraphicsDescriptors();
    const bool unconditional_clear = is_clear && aspects.indirect_buffer == nullptr;
    m_texture_cache.UpdateRenderTargets(unconditional_clear,
                                        unconditional_clear ? clear : nullptr);

    Framebuffer* const framebuffer = m_texture_cache.GetFramebuffer();
    m_current_framebuffer = framebuffer;
    if (framebuffer == nullptr) {
        return false;
    }

    m_color_alias_mask = framebuffer->ColorAliasMask();
    m_color_alias_groups = framebuffer->ColorAliasGroups();
    if (m_alias_framebuffer != framebuffer) {
        m_alias_framebuffer = framebuffer;
        m_alias_scratch = m_color_alias_mask;
    }
    if (!is_clear) {
        // Not opened here on purpose. One encoder is open per command buffer, so an
        // upload recorded after this closes the render encoder and the draw does
        // nothing. The pass is remembered and reopened right before the draw.
        m_render_pass = framebuffer->GetRenderPassState();
        m_has_render_pass = true;
        return true;
    }
    RenderPassState pass = framebuffer->GetRenderPassState();

    if (is_clear) {
        // A clear is free on tile-based hardware when expressed as the pass's
        // load action, and expensive as a draw. Only the attachments the guest
        // named, though - clearing all of them wipes a target it meant to keep.
        const VideoCommon::IR::ClearCommand& command = *clear;

        // A load action has no channel mask, no stencil write mask and no
        // rectangle. Decided BEFORE any, since the drawn path reuses `pass`.
        const bool partial_channels = aspects.color && aspects.color_mask != 0xfu;
        const bool partial_stencil = aspects.stencil && aspects.stencil_mask != 0xffu;

        const float clear_scale = m_texture_cache.IsRescaling()
                                    ? videoSettings.resolution_info.up_factor
                                    : 1.0f;
        const int64_t area_w = static_cast<int64_t>(pass.render_area_width);
        const int64_t area_h = static_cast<int64_t>(pass.render_area_height);
        const ScissorBounds area =
            command.use_scissor != 0
                ? GuestScissor(*ir_draw->viewports, 0, clear_scale, area_w, area_h)
                : ScissorBounds{0, 0, area_w, area_h};
        const bool partial_area =
            area.left != 0 || area.top != 0 || area.right != area_w || area.bottom != area_h;
        const bool needs_draw = partial_area || partial_channels || partial_stencil ||
                                aspects.indirect_buffer != nullptr;

        if (!needs_draw) {
            for (uint32_t index = 0; index < pass.num_color; ++index) {
                if (pass.color[index].texture == nullptr) {
                    continue;
                }
                if (!aspects.color || index != aspects.color_target) {
                    continue;
                }
                pass.color[index].load_action = LoadAction::Clear;
                pass.color[index].clear_color =
                    ConvertClearColor(command, ir_draw->targets->output_formats[index]);
            }
            if (pass.depth_stencil.texture != nullptr) {
                if (aspects.depth) {
                    pass.depth_stencil.depth_load = LoadAction::Clear;
                    pass.depth_stencil.clear_depth = command.depth_value;
                }
                if (aspects.stencil && pass.depth_stencil.has_stencil) {
                    pass.depth_stencil.stencil_load = LoadAction::Clear;
                    pass.depth_stencil.clear_stencil = command.stencil_value;
                }
            }
        }

        // A load action otherwise covers every slice of the pass, and Metal
        // will not trim an over-long range.
        const uint32_t attachment_layers = (std::max)(1u, pass.num_layers);
        const uint32_t first_layer = (std::min)(aspects.layer, attachment_layers - 1);
        const uint32_t layer_count =
            (std::min)((std::max)(1u, aspects.layer_count), attachment_layers - first_layer);
        if (aspects.color && aspects.color_target < pass.color.size()) {
            pass.color[aspects.color_target].slice += first_layer;
            if (pass.color[aspects.color_target].resolve_texture != nullptr) {
                pass.color[aspects.color_target].resolve_slice += first_layer;
            }
        }
        if (aspects.depth || aspects.stencil) {
            pass.depth_stencil.slice += first_layer;
        }
        pass.num_layers = layer_count;

        if (!needs_draw && first_layer > 0 && layer_count > 1) {
            // Metal rejects non-zero attachment slice together with renderTargetArrayLength > 1.
            // Clear each requested slice individually when clearing a subrange starting past 0.
            RenderPassState slice_pass = pass;
            slice_pass.num_layers = 1;
            const uint32_t base_color_slice =
                (aspects.color && aspects.color_target < pass.color.size())
                    ? pass.color[aspects.color_target].slice
                    : 0;
            const uint32_t base_depth_slice = pass.depth_stencil.slice;
            ScratchUnwrittenAliases(
                slice_pass, aspects.color ? (1u << aspects.color_target) : 0u);
            for (uint32_t layer = 0; layer < layer_count; ++layer) {
                if (aspects.color && aspects.color_target < slice_pass.color.size()) {
                    slice_pass.color[aspects.color_target].slice = base_color_slice + layer;
                }
                if (aspects.depth || aspects.stencil) {
                    slice_pass.depth_stencil.slice = base_depth_slice + layer;
                }
                m_query_cache_runtime.BeginPassVisibility(slice_pass);
                m_scheduler.RequestRenderPass(slice_pass);
            }
            m_render_pass = slice_pass;
            m_has_render_pass = true;
            return true;
        }

        ScratchUnwrittenAliases(
            pass, aspects.color ? (1u << aspects.color_target) : 0u);

        if (needs_draw) {
            // Metal has no clear-rect, so a partial clear is a scissored draw.
            std::array<uint32_t, 4> raw_clear_color{};
            std::memcpy(raw_clear_color.data(), command.color.data(), sizeof(raw_clear_color));
            const bool clear_depth = aspects.depth && pass.depth_stencil.texture != nullptr;
            const bool clear_stencil = aspects.stencil && pass.depth_stencil.has_stencil;
            if (layer_count > 1) {
                // clear_vertex draws into layer 0 only (and Metal rejects slice > 0 with
                // renderTargetArrayLength > 1), so clear each slice individually.
                RenderPassState slice_pass = pass;
                slice_pass.num_layers = 1;
                const uint32_t base_color_slice =
                    (aspects.color && aspects.color_target < pass.color.size())
                        ? pass.color[aspects.color_target].slice
                        : 0;
                const uint32_t base_depth_slice = pass.depth_stencil.slice;
                for (uint32_t layer = 0; layer < layer_count; ++layer) {
                    if (aspects.color && aspects.color_target < slice_pass.color.size()) {
                        slice_pass.color[aspects.color_target].slice = base_color_slice + layer;
                    }
                    if (aspects.depth || aspects.stencil) {
                        slice_pass.depth_stencil.slice = base_depth_slice + layer;
                    }
                    m_query_cache_runtime.BeginPassVisibility(slice_pass);
                    m_scheduler.RequestRenderPass(slice_pass);
                    m_blit_image.ClearAttachments(
                        slice_pass, aspects.color_target, aspects.color, clear_depth,
                        clear_stencil, raw_clear_color, command.depth_value, command.stencil_value,
                        static_cast<int32_t>(area.left), static_cast<int32_t>(area.top),
                        static_cast<int32_t>(area.right), static_cast<int32_t>(area.bottom),
                        aspects.color_mask, aspects.stencil_mask,
                        aspects.indirect_buffer, aspects.indirect_offset);
                }
                m_render_pass = slice_pass;
                m_has_render_pass = true;
                return true;
            }
            m_query_cache_runtime.BeginPassVisibility(pass);
            m_render_pass = pass;
            m_has_render_pass = true;
            m_scheduler.RequestRenderPass(pass);
            m_blit_image.ClearAttachments(
                pass, aspects.color_target, aspects.color, clear_depth, clear_stencil,
                raw_clear_color, command.depth_value, command.stencil_value,
                static_cast<int32_t>(area.left), static_cast<int32_t>(area.top),
                static_cast<int32_t>(area.right), static_cast<int32_t>(area.bottom),
                aspects.color_mask, aspects.stencil_mask, aspects.indirect_buffer,
                aspects.indirect_offset);
            return true;
        }
    }

    // Not opened here on purpose. One encoder is open per command buffer, so an
    // upload recorded after this closes the render encoder and the draw does
    // nothing. The pass is remembered and reopened right before the draw.
    m_query_cache_runtime.BeginPassVisibility(pass);
    m_render_pass = pass;
    m_has_render_pass = true;

    if (is_clear) {
        m_scheduler.RequestRenderPass(pass);
    }
    return true;
}

uint32_t RasterizerMetal::WrittenColorAttachments(const GraphicsPipeline& pipeline) const {
    return pipeline.WrittenColorAttachments();
}

uint32_t RasterizerMetal::AliasScratch(uint32_t num_color, uint32_t written) const {
    // Two slots on one image each get their own tile memory, and which of them
    // a tile stores last differs from tile to tile: the image ends up a
    // checkerboard of both. Only a slot this draw writes keeps the real image,
    // the others render into memoryless scratch that is never stored.
    // A group this draw writes keeps only its writers. A group it leaves alone
    // keeps the previous draw's choice, so the open pass stays compatible.
    const uint32_t aliased = m_color_alias_mask & ((1u << num_color) - 1u);
    uint32_t scratch = 0;
    for (uint32_t bits = aliased; bits != 0; bits &= bits - 1) {
        const uint32_t group = m_color_alias_groups[std::countr_zero(bits)];
        uint32_t writers = group & written;
        // Several slots of one image each written: only one may store it, or every tile
        // ends up holding whichever slot stored last.
        if (std::popcount(writers) > 1) {
            writers = writers & (0u - writers);
        }
        scratch |= writers != 0 ? group & ~writers : group & m_alias_scratch;
    }
    return scratch;
}

void RasterizerMetal::ScratchUnwrittenAliases(RenderPassState& pass, uint32_t written) {
    const uint32_t aliased = m_color_alias_mask & ((1u << pass.num_color) - 1u);
    if (aliased == 0) {
        return;
    }
    uint32_t scratch = AliasScratch(pass.num_color, written);
    m_alias_scratch = scratch;
    if (std::popcount(aliased & written) > 1) {
        static std::atomic<uint32_t> reported{0};
        if (reported++ < 4) {
            LOG_WARNING(Render_Metal, "Draw writes {} aliased colour attachments (mask {:#x})",
                        std::popcount(aliased & written), aliased & written);
        }
    }
    // Layered passes need array scratch targets, not handled yet.
    if (pass.num_layers > 1) {
        return;
    }
    for (; scratch != 0; scratch &= scratch - 1) {
        const uint32_t index = static_cast<uint32_t>(std::countr_zero(scratch));
        ColorAttachment& attachment = pass.color[index];
        if (attachment.texture == nullptr || attachment.resolve_texture != nullptr) {
            continue;
        }
        MTL::Texture* const target = m_texture_cache_runtime.GetScratchAttachment(
            attachment.texture->pixelFormat(), pass.render_area_width, pass.render_area_height,
            pass.sample_count);
        if (target == nullptr) {
            continue;
        }
        attachment.texture = target;
        attachment.level = 0;
        attachment.slice = 0;
        attachment.load_action = LoadAction::DontCare;
        attachment.store_action = StoreAction::DontCare;
    }
}

void RasterizerMetal::CommitPendingReadbacks() {
    if (!m_texture_cache.has_pending_readback_commit.load(std::memory_order_relaxed)) {
        return;
    }
    if (m_texture_cache.has_pending_readback_commit.exchange(false, std::memory_order_relaxed)) {
        m_fence_manager.SignalReference();
    }
}

RasterizerMetal::DirectTable RasterizerMetal::BuildDirectTextureTable(
    const CompactStageInfo& info, const VideoCommon::RuntimeTextureTable& table,
    bool track_rescaling, bool is_compute) {
    boost::container::small_vector<DirectTableBinding, 4> bindings;
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        if (desc.is_direct) {
            bindings.push_back({desc.count, desc.type, desc.is_multisample});
        }
    }
    if (bindings.empty() && info.runtime_sampler_count == 0) {
        return {};
    }

    const uint64_t tick = m_scheduler.CurrentTick();
    const uint64_t view_generation = m_texture_cache_runtime.ViewGeneration();
    for (const DirectTableCacheEntry& entry : m_direct_table_cache) {
        if (entry.table.buffer.buffer != nullptr && entry.tick == tick &&
            entry.view_generation == view_generation && entry.table_version == table.version &&
            entry.is_compute == is_compute && entry.is_rescaling == track_rescaling &&
            entry.runtime_sampler_count == info.runtime_sampler_count &&
            entry.bindings == bindings) {
            return entry.table;
        }
    }

    // SPIRV-Cross puts the sampled-image arrays first and then the separate samplers.
    // Fill each array with its typed null texture and patch only the live TIC entries.
    m_argument_buffer.Reset();
    const ImageView& null_view = m_texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    bool has_copy_view = false;
    DirectTable result;
    for (size_t binding_index = 0; binding_index < bindings.size(); ++binding_index) {
        const auto& [count, type, is_multisample] = bindings[binding_index];
        const uint64_t null_texture = null_view.ResourceId(type, is_multisample);
        const std::span<uint64_t> slots = m_argument_buffer.AppendSlots(count, null_texture);
        bool is_rescaled = false;
        for (const auto& [index, id] : table.images) {
            if (index >= count) {
                break;
            }
            const ImageView& view = m_texture_cache.GetImageView(id);
            if (view.IsIntegerFormat()) {
                continue;
            }
            const uint64_t texture = view.ResourceId(type, is_multisample);
            has_copy_view |= view.HasVolumeCopy();
            if (texture != 0) {
                slots[index] = texture;
                if (track_rescaling && !is_rescaled) {
                    is_rescaled = m_texture_cache.IsRescaling(view);
                }
            }
        }
        if (is_rescaled && binding_index < result.rescaled.size()) {
            result.rescaled.set(binding_index);
        }
    }
    for (uint32_t index = 0; index < info.runtime_sampler_count; ++index) {
        const VideoCommon::SamplerId id = index < table.samplers.size() ? table.samplers[index]
                                                      : VideoCommon::NULL_SAMPLER_ID;
        const Sampler& state = m_texture_cache.GetSampler(id);
        MTL::SamplerState* const handle = state.HasAddedAnisotropy() ? state.HandleWithDefaultAnisotropy()
                                                       : state.Handle();
        m_argument_buffer.AddBufferAddress(state.ResourceId(handle));
    }
    result.slot_count = m_argument_buffer.SlotCount();
    result.buffer = m_argument_buffer.Build();
    // Sliced volumes and resolved MSAA views require a fresh content check on each bind.
    if (!has_copy_view && result.buffer.buffer != nullptr) {
        DirectTableCacheEntry& entry = m_direct_table_cache[m_direct_table_cache_next++ &
                                           (m_direct_table_cache.size() - 1)];
        entry.bindings = std::move(bindings);
        entry.tick = m_scheduler.CurrentTick();
        entry.view_generation = m_texture_cache_runtime.ViewGeneration();
        entry.table_version = table.version;
        entry.runtime_sampler_count = info.runtime_sampler_count;
        entry.is_rescaling = track_rescaling;
        entry.is_compute = is_compute;
        entry.table = result;
    }
    return result;
}

// Handles come from the launch descriptor's constant buffers instead of
// Maxwell's shader stages, and header indexing from linked_tsc. Otherwise the
// same walk in declaration order, which is what SPIRV-Cross numbers by.
bool RasterizerMetal::ConfigureComputeResources(
    const VideoCommon::IR::ComputeCommand& qmd, ComputePipeline& pipeline,
    StagingBufferRef& out_argument_buffer, StagingBufferRef& out_table_argument_buffer,
    std::array<uint32_t, 6>& out_rescaling_masks,
    std::array<uint32_t, BufferCache::MAX_WRITE_TRACK_SLOTS * 2>& out_write_tracking,
    uint32_t& out_write_tracking_bytes, RuntimeImageWriteState& out_runtime_image_writes,
    ComputeDispatchAccesses& out_accesses, ComputePipeline** out_pipeline) {
    out_accesses.Reset();
    out_table_argument_buffer = {};
    out_rescaling_masks.fill(0);
    out_write_tracking.fill(BufferCache::WRITE_TRACK_DISABLED);
    out_write_tracking_bytes = 0;
    out_runtime_image_writes.mask = {};
    out_runtime_image_writes.mask_words = 0;
    out_runtime_image_writes.has_candidates = false;
    out_runtime_image_writes.views.clear();
    const CompactStageInfo& info = pipeline.GetInfo();
    const bool via_header_index = qmd.linked_samplers;

    boost::container::small_vector<VideoCommon::ImageViewInOut, 32> views;
    boost::container::small_vector<VideoCommon::SamplerId, 32> samplers;

    Common::ScopedLockBoth lock{m_texture_cache.mutex, m_buffer_cache.mutex};

    m_texture_cache.SynchronizeComputeDescriptors(qmd);
    m_buffer_cache.SetComputeUniformBufferState(info.constant_buffer_mask,
                                                &pipeline.UniformBufferSizes());

    m_buffer_cache.UnbindComputeStorageBuffers();
    uint32_t ssbo_index = 0;
    for (const Shader::StorageBufferDescriptor& desc : info.storage_buffers_descriptors) {
        m_buffer_cache.BindComputeStorageBuffer(qmd, ssbo_index, desc);
        ++ssbo_index;
    }

    // A descriptor can name a constant buffer the launch descriptor never
    // enabled, whose address walks into unmapped guest memory.
    const auto cbuf_enabled = [&](uint32_t index) {
        return qmd.Enabled(index);
    };
    VideoCommon::DescriptorCbufReader<8> cbuf_reader;
    const auto bind = [&](uint32_t bank, uint32_t count) {
        using Bound = decltype(cbuf_reader.Bind(*gpu_memory, 0, 0, 0, 0));
        if (!cbuf_enabled(bank)) {
            return std::optional<Bound>{};
        }
        return std::optional<Bound>{cbuf_reader.Bind(*gpu_memory, bank, qmd.constant_buffer_addresses[bank],
                                                     qmd.constant_buffer_sizes[bank], count)};
    };
    const auto add_views = [&]<typename Descriptor>(const std::vector<Descriptor>& descriptors,
                                                        bool images) {
        for (const Descriptor& desc : descriptors) {
            bool blacklist = false;
            if constexpr (requires { desc.is_written; }) {
                blacklist = images && desc.is_written;
            }
            if constexpr (requires { desc.is_direct; }) {
                if (desc.is_direct) {
                    // The shader indexes the texture table with a runtime handle.
                    for (uint32_t index = 0; index < desc.count; ++index) {
                        const bool is_3d = m_texture_cache.IsCompute3DImage(
                            index, desc.is_integer, desc.is_signed);
                        views.push_back({.index = is_3d ? index : UINT32_MAX,
                                         .blacklist = blacklist});
                    }
                    continue;
                }
            }
            ForEachTextureHandle(desc, bind, via_header_index, [&](auto handle) {
                views.push_back({.index = handle.first, .blacklist = blacklist});
            });
        }
    };

    add_views(info.texture_buffer_descriptors, false);
    add_views(info.image_buffer_descriptors, false);
    uint32_t direct_image_count = 0;
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        if (desc.is_direct) {
            direct_image_count = std::max(direct_image_count, desc.count);
            continue;
        }
        ForEachTextureHandle(desc, bind, via_header_index, [&](auto handle) {
            views.push_back({.index = handle.first, .depth_compare = desc.is_depth});
            samplers.push_back(m_texture_cache.GetComputeSamplerId(handle.second));
        });
    }
    add_views(info.image_descriptors, true);

    m_texture_cache.FillComputeImageViews(std::span(views.data(), views.size()));
    const bool track_rescaling = m_texture_cache.IsRescaling() && info.uses_rescaling_uniform;
    DirectTable direct_table;
    if (direct_image_count != 0 || info.runtime_sampler_count != 0) {
        for (;;) {
            const uint64_t epoch = m_texture_cache.ImageViewEpoch();
            const VideoCommon::RuntimeTextureTable& table = m_texture_cache.PrepareComputeTextureTable(
                qmd, direct_image_count, info.runtime_sampler_count);
            if (views.empty() || epoch == m_texture_cache.ImageViewEpoch()) {
                direct_table = BuildDirectTextureTable(info, table, track_rescaling, true);
                break;
            }
            m_texture_cache.FillComputeImageViews(std::span(views.data(), views.size()));
        }
        if (direct_table.buffer.buffer == nullptr) {
            return false;
        }
        out_table_argument_buffer = direct_table.buffer;
    }
    if (out_pipeline != nullptr && pipeline.HasNumericTypeBindings()) [[unlikely]] {
        *out_pipeline = pipeline.ResolveNumericVariant(
            qmd, std::span<const VideoCommon::ImageViewInOut>(views.data(), views.size()),
            [&](VideoCommon::ImageViewId id) noexcept {
                return m_texture_cache.GetImageView(id).format;
            });
        if (*out_pipeline == nullptr) {
            return false;
        }
    }

    // Texel buffers are linear textures the *buffer* cache builds. The texture
    // cache resolved them only to recover each one's address and size.
    {
        m_buffer_cache.UnbindComputeTextureBuffers();
        size_t texel_view_it = 0;
        BindTexelBuffers(std::nullopt, info.texture_buffer_descriptors,
                         info.image_buffer_descriptors, std::span(views.data(), views.size()),
                         texel_view_it);
    }

    m_buffer_cache.UpdateComputeBuffers(qmd);

    m_argument_buffer.Reset();
    m_buffer_cache_runtime.ClearPendingBindings();
    m_buffer_cache.SetComputeWriteTracking(info.write_tracking_slots);
    m_buffer_cache.BindHostComputeBuffers(qmd);
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_texture_cache.RecordComputeImageAccesses(
            std::span<const VideoCommon::ImageViewInOut>(views.data(), views.size()),
            direct_image_count != 0);
    }
    const std::span<const uint32_t> tracking_words = m_buffer_cache.ComputeWriteTracking();
    out_write_tracking_bytes = static_cast<uint32_t>(tracking_words.size_bytes());
    std::ranges::copy(tracking_words, out_write_tracking.begin());
    // Same over-read protection the graphics path has. Metal has no
    // robustBufferAccess to bound it. Uniform buffers appear first in pending
    // bindings in ascending constant_buffer_mask bit order, followed by SSBOs.
    const VideoCommon::ComputeUniformBufferSizes& compute_sizes = pipeline.UniformBufferSizes();
    const uint32_t num_cbufs = static_cast<uint32_t>(std::popcount(info.constant_buffer_mask));
    uint32_t remaining_cbuf_mask = info.constant_buffer_mask;
    uint32_t pending_idx = 0;
    for (const BufferBinding& binding : m_buffer_cache_runtime.GetPendingBindings()) {
        BufferBinding bound = binding;
        if (pending_idx < num_cbufs && remaining_cbuf_mask != 0) {
            const uint32_t slot = static_cast<uint32_t>(std::countr_zero(remaining_cbuf_mask));
            remaining_cbuf_mask &= remaining_cbuf_mask - 1;
            if (slot < compute_sizes.size()) {
                m_buffer_cache_runtime.ExtendUniformBinding(bound, compute_sizes[slot]);
            }
        }
        ++pending_idx;
        if (bound.is_written) {
            m_argument_buffer.AddStorageBuffer(bound.buffer, bound.offset, bound.size, true);
        } else {
            m_argument_buffer.AddUniformBuffer(bound.buffer, bound.offset, bound.size);
        }
    }

    RescalingMasks rescaling{};

    size_t view_it = 0;
    size_t sampler_it = 0;
    AddTexelBufferArguments(info.texture_buffer_descriptors, info.image_buffer_descriptors, view_it);
    const ImageView& null_view = m_texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    size_t direct_index = 0;
    boost::container::small_vector<uint64_t, 64> array_samplers;
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        bool desc_rescaled = false;
        if (desc.is_direct) {
            if (track_rescaling) {
                rescaling.PushTexture(direct_index < direct_table.rescaled.size() &&
                                      direct_table.rescaled[direct_index]);
            }
            ++direct_index;
            continue;
        }
        const uint64_t null_tex_id = null_view.ResourceId(desc.type, desc.is_multisample);
        // SPIRV-Cross lays out combined sampled-image arrays in Tier 2 argument
        // buffers as two contiguous arrays: `array<texture, N> [[id(b)]]` followed
        // by `array<sampler, N> [[id(b + N)]]`, NOT interleaved (tex_i, smplr_i).
        const bool is_array = desc.count > 1;
        if (is_array) {
            array_samplers.clear();
            array_samplers.reserve(desc.count);
        }
        for (uint32_t element = 0; element < desc.count; ++element) {
            const VideoCommon::ImageViewId view_id = views[view_it++].id;
            const VideoCommon::SamplerId sampler_id = samplers[sampler_it++];
            const Sampler& sampler_state = m_texture_cache.GetSampler(sampler_id);
            uint64_t texture_id = 0;
            uint64_t sampler = 0;
            if (view_id) {
                const ImageView& view = m_texture_cache.GetImageView(view_id);
                if (track_rescaling) {
                    desc_rescaled |= m_texture_cache.IsRescaling(view);
                }
                texture_id = view.ResourceId(desc.type, desc.is_multisample);
                if (desc.samples_from_binding) [[unlikely]] {
                    VideoCommon::CheckQueriedTextureSamples(desc.is_multisample, view.Samples());
                }
                sampler = sampler_state.ResourceId(SamplerFor(sampler_state, view));
            }
            if (texture_id == 0) {
                texture_id = null_tex_id;
                sampler = sampler_state.ResourceId(sampler_state.Handle());
            }
            if (is_array) {
                m_argument_buffer.AddSlot(texture_id);
                array_samplers.push_back(texture_id != 0 ? sampler : 0);
            } else {
                m_argument_buffer.AddTextureIds(texture_id, sampler);
            }
        }
        if (is_array) {
            m_argument_buffer.AddRawSlots(array_samplers);
        }
        if (track_rescaling) {
            rescaling.PushTexture(desc_rescaled);
        }
    }
    if (info.runtime_image_write_mask_words != 0) {
        out_runtime_image_writes.mask_words = info.runtime_image_write_mask_words;
        out_runtime_image_writes.views.assign(info.runtime_image_write_mask_words * 32u,
                                              VideoCommon::NULL_IMAGE_VIEW_ID);
        size_t img_view_it = view_it;
        for (const Shader::ImageDescriptor& desc : info.image_descriptors) {
            for (uint32_t element = 0; element < desc.count; ++element) {
                const VideoCommon::ImageViewId id = views[img_view_it++].id;
                if (desc.is_direct && id != VideoCommon::NULL_IMAGE_VIEW_ID &&
                    element < out_runtime_image_writes.views.size()) {
                    out_runtime_image_writes.views[element] = id;
                    out_runtime_image_writes.has_candidates = true;
                }
            }
        }
    }
    AddImageArguments(info.image_descriptors, std::span(views.data(), views.size()), view_it,
                      null_view, track_rescaling ? &rescaling : nullptr, nullptr);
    if (info.runtime_image_write_mask_words != 0) {
        const uint32_t mask_bytes = info.runtime_image_write_mask_words * sizeof(uint32_t);
        out_runtime_image_writes.mask = m_staging_pool.Request(mask_bytes, MemoryUsage::Download);
        if (out_runtime_image_writes.mask.buffer != nullptr) {
            std::memset(out_runtime_image_writes.mask.mapped_span.data(), 0, mask_bytes);
            m_argument_buffer.AddBufferAddress(out_runtime_image_writes.mask.gpu_address);
        } else {
            out_runtime_image_writes.has_candidates = false;
            m_argument_buffer.AddBufferAddress(m_buffer_cache_runtime.GetWriteSinkAddress());
        }
    }
    if (info.write_tracking_slots != 0) {
        MTL::Buffer* const bitmap = m_buffer_cache_runtime.WriteTrackBitmap();
        m_argument_buffer.AddBufferAddress(bitmap != nullptr
                                               ? bitmap->gpuAddress()
                                               : m_buffer_cache_runtime.GetWriteSinkAddress());
        // Not an access to order: shaders only set its bits with atomics, in any order, and its
        // readback starts with a barrier.
    }
    out_accesses.dynamic_image_reads = out_table_argument_buffer.buffer != nullptr;
    out_accesses.untracked = info.runtime_image_write_mask_words != 0;
    m_buffer_cache.ForEachBoundComputeBuffer(
        out_accesses.untracked,
        [&out_accesses](const MTL::Buffer* buf, uint64_t off, uint64_t sz, DAddr da, uint32_t dsz, bool is_w) {
            out_accesses.PushBuffer(buf, off, sz, da, dsz, is_w);
        });
    for (const VideoCommon::ImageViewInOut& vw : views) {
        if (vw.id != VideoCommon::NULL_IMAGE_VIEW_ID) {
            const VideoCommon::ImageId image_id = m_texture_cache.GetImageView(vw.id).image_id;
            out_accesses.PushImage(nullptr, image_id.index, vw.blacklist);
        }
    }

    if (track_rescaling) {
        out_rescaling_masks = rescaling.Data();
    }
    const uint32_t written = m_argument_buffer.SlotCount();
    out_argument_buffer = m_argument_buffer.Build();

    const uint32_t written_table = direct_table.slot_count;
    if (pipeline.IsBuilt()) {
        const uint32_t expected = pipeline.ExpectedArgumentSlots();
        const uint32_t expected_table = pipeline.ExpectedTableArgumentSlots();
        if (expected != written || expected_table != written_table) {
            static std::atomic<uint32_t> warned{0};
            if (warned++ < 16) {
                LOG_WARNING(Render_Metal,
                            "Compute argument buffer mismatch: expected={}, wrote={}, "
                            "expected_table={}, wrote_table={}, rt_img_mask_words={}, typeless_w={}",
                            expected, written, expected_table, written_table,
                            info.runtime_image_write_mask_words, info.uses_typeless_image_writes);
            }
            return false;
        }
    }
    return written == 0 || out_argument_buffer.buffer != nullptr;
}


void RasterizerMetal::DrawTexture(const VideoCommon::IR::DrawTextureCommand& state) {
    CommitPendingReadbacks();
    if (maxwell3d == nullptr) {
        return;
    }
    SCOPE_EXIT {
        m_gpu.TickWork();
    };
    TakeBlockChanges();

    std::scoped_lock lock{m_texture_cache.mutex};
    m_texture_cache.SynchronizeGraphicsDescriptors();
    m_texture_cache.UpdateRenderTargets(false);

    const Framebuffer* const framebuffer = m_texture_cache.GetFramebuffer();
    if (framebuffer == nullptr) {
        return;
    }
    const ImageView& texture = m_texture_cache.GetImageView(state.src_texture);

    const bool src_rescaling = m_texture_cache.IsRescaling() && texture.IsRescaled();
    const bool dst_rescaling = m_texture_cache.IsRescaling() && framebuffer->IsRescaled();
    const VideoCommon::DrawTextureRegions regions{state, dst_rescaling, src_rescaling};

    // Not the multisampled stand-in of a 1x target, which is loaded from the target
    const ColorAttachment& color = framebuffer->GetRenderPassState().color[0];
    MTL::Texture* const dst =
        color.resolve_texture != nullptr ? color.resolve_texture : color.texture;
    MTL::Texture* const src = texture.Handle(Shader::TextureType::Color2D) != nullptr
                                  ? texture.Handle(Shader::TextureType::Color2D)
                                  : texture.RenderTarget();
    if (dst == nullptr || src == nullptr) {
        return;
    }
    MTL::SamplerState* override_sampler = nullptr;
    if (const Sampler* const guest_sampler =
            m_texture_cache.GetGraphicsSampler(state.src_sampler);
        guest_sampler != nullptr) {
        override_sampler = SamplerFor(*guest_sampler, texture);
    }

    // DrawTexture follows the same scissor selection and scaling as a regular draw
    // (matches Vulkan PR #553).
    const float dst_scale = dst_rescaling ? videoSettings.resolution_info.up_factor : 1.0f;
    const IR::ViewportsBlock& viewports = *ir_draw->viewports;
    std::optional<MTL::ScissorRect> scissor;
    if (viewports.whole_render_area != 0 || (viewports.scissor_mask & 1) != 0) {
        scissor = DrawScissor(viewports, 0, dst_scale, static_cast<int64_t>(dst->width()),
                              static_cast<int64_t>(dst->height()));
        if (scissor->width == 0 || scissor->height == 0) {
            return;
        }
    }

    m_blit_image.BlitColor(dst, src, regions.dst, regions.src,
                           VideoCommon::IR::BlitFilter::Bilinear, scissor, override_sampler);
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_texture_cache.RecordDrawTextureAccesses(m_scheduler.CurrentTick(), texture);
    }
    m_texture_cache.MarkRenderTargetsWritten(~0U, false);
}

void RasterizerMetal::Clear(const VideoCommon::IR::ClearCommand& clear) {
    CommitPendingReadbacks();
    if (!maxwell3d) {
        return;
    }
    TakeBlockChanges();
    MTL::Buffer* cond_indirect_buffer = nullptr;
    uint32_t cond_indirect_offset = 0;
    if (m_query_cache_runtime.HasActiveGpuPredicate(maxwell3d)) {
        const auto eval_cpu = [&]() -> bool {
            return m_query_cache_runtime.EvaluateGpuPredicateOnCpu(
                gpu_memory, maxwell3d,
                [this](DAddr addr, uint64_t size) { m_query_cache.FlushRegion(addr, size); });
        };
        if (m_query_cache_runtime.IsGpuPredicateCpuResolved()) {
            if (!m_query_cache_runtime.GpuPredicateCpuResult()) {
                return;
            }
        } else if (!m_query_cache_runtime.IsGpuPredicateFromBuffer() &&
                   m_scheduler.IsFree(m_query_cache_runtime.GpuPredicateWaitTick())) {
            if (!eval_cpu()) {
                return;
            }
        } else if (m_buffer_cache_runtime.GetIndexPass().HasConditionalDraw()) {
            // Evaluate the conditional clear on the GPU via an indirect 3-vertex
            // drawn clear instead of stalling the CPU with ReadBlock()/Scheduler::Wait().
            if (m_query_cache_runtime.GpuPredicateWaitTick() >= m_scheduler.CurrentTick()) {
                m_scheduler.Flush();
            }
            const PatchedIndirect cond_args =
                m_query_cache_runtime.MakePredicatedDraw(DrawParams{.num_instances = 1, .num_vertices = 3});
            if (cond_args.valid) {
                cond_indirect_buffer = cond_args.buffer;
                cond_indirect_offset = cond_args.offset;
            } else if (!eval_cpu()) {
                return;
            }
        } else if (!eval_cpu()) {
            return;
        }
    }
    // FlushWork()/++m_draw_counter belong here, a clear-dominated frame
    // otherwise never hits the mid-frame commit cadence and FlushCommands
    // early-returns on m_draw_counter == 0. Left out while we bisect a rendering
    // artifact. Tried putting it back and reverted it, Z-A came back with
    // full-screen vertical striping. Do not restore without a Z-A run.

    m_gpu.TickWork();
    if (gpu_memory) {
        gpu_memory->FlushCaching();
    }
    // The clear is expressed entirely by the load actions UpdateRenderTargets
    // sets. It must clear no more than `clear_surface` names, or a depth-only
    // clear also blanks colour.
    const uint32_t color_mask = ((clear.color_mask & 1u) != 0 ? MTL::ColorWriteMaskRed : 0u) |
                           ((clear.color_mask & 2u) != 0 ? MTL::ColorWriteMaskGreen : 0u) |
                           ((clear.color_mask & 4u) != 0 ? MTL::ColorWriteMaskBlue : 0u) |
                           ((clear.color_mask & 8u) != 0 ? MTL::ColorWriteMaskAlpha : 0u);
    const ClearAspects aspects{
        .color = color_mask != 0,
        .depth = clear.depth,
        .stencil = clear.stencil,
        .color_target = clear.target,
        .layer = clear.layer,
        .layer_count = clear.layer_count,
        .color_mask = color_mask,
        .stencil_mask = ir_draw->depth_stencil->front.write_mask & 0xffu,
        .indirect_buffer = cond_indirect_buffer,
        .indirect_offset = cond_indirect_offset,
    };
    if (!aspects.color && !aspects.depth && !aspects.stencil) {
        return;
    }

    UpdateRenderTargets(true, aspects, &clear);
    std::scoped_lock lock{m_texture_cache.mutex};
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_texture_cache.RecordClearAccesses(m_scheduler.CurrentTick(), clear);
    }
    m_texture_cache.MarkRenderTargetsWritten(
        aspects.color ? 1u << aspects.color_target : 0u, aspects.depth || aspects.stencil);
}

void RasterizerMetal::DispatchCompute(const VideoCommon::IR::ComputeCommand& command) {
    CommitPendingReadbacks();
    // Drains the guest's pending sync requests, see Clear().
    m_gpu.TickWork();
    if (gpu_memory) {
        gpu_memory->FlushCaching();
    }
    // See the note in Clear(): the same FlushWork()/++m_draw_counter pair is
    // out here for the same bisect, and for the same Z-A striping.

    ComputePipeline* pipeline = m_pipeline_cache.CurrentComputePipeline(command);
    if (pipeline == nullptr) {
        static std::atomic<uint32_t> skipped{0};
        const uint32_t n = ++skipped;
        if (n == 1 || n % 10000 == 0) {
            LOG_WARNING(Render_Metal, "Compute dispatch skipped, no pipeline ({} so far)", n);
        }
        return;
    }

    // If this compute pipeline is still compiling on a worker thread, flush any
    // previously encoded draws, occlusion queries, readbacks, and fences before
    // queuing the command that will block MetalWorker in WaitBuilt(). Otherwise
    // prior ticks stay trapped behind the compile and freeze faulting guest CPUs
    // in HasPendingResult -> Scheduler::Wait (starving guest audio).
    if (!pipeline->IsBuilt()) {
        m_scheduler.Flush();
    }

    // Close any open render pass (and fire any pending pass-boundary flush) BEFORE
    // ConfigureComputeResources binds buffers and stamps MarkUsage()/argument buffers,
    // so the compute dispatch is guaranteed to land in the same submission tick.
    m_scheduler.RequestOutsideRenderPassOperationContext();
    m_scheduler.DeferBoundaryFlush(true);
    SCOPE_EXIT {
        m_scheduler.DeferBoundaryFlush(false);
    };
    const uint64_t bind_tick = m_scheduler.CurrentTick();
    VideoCommon::Coherence::ScopedDependencyCommand dep_cmd;
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        dep_cmd.BeginTentative(&m_coherence_manager.Dependencies(),
                      VideoCommon::Coherence::CommandDescriptor{
                          .kind = command.indirect_address
                                      ? VideoCommon::Coherence::CommandClass::ComputeIndirect
                                      : VideoCommon::Coherence::CommandClass::Compute,
                          .tick = bind_tick,
                          .mapping_gen = m_coherence_manager.MappingGeneration(),
                          .gpu_mapping_gen = gpu_memory ? gpu_memory->MappingGeneration() : 0,
                      });
    }

    StagingBufferRef argument_buffer{};
    StagingBufferRef table_argument_buffer{};
    std::array<uint32_t, 6> compute_rescaling_masks{};
    std::array<uint32_t, BufferCache::MAX_WRITE_TRACK_SLOTS * 2> compute_write_tracking{};
    uint32_t compute_write_tracking_bytes = 0;
    RuntimeImageWriteState runtime_image_writes{};
    ComputeDispatchAccesses dispatch_accesses{};
    ComputePipeline* active_pipeline = pipeline;
    if (!ConfigureComputeResources(command, *pipeline, argument_buffer, table_argument_buffer,
                                   compute_rescaling_masks, compute_write_tracking,
                                   compute_write_tracking_bytes, runtime_image_writes,
                                   dispatch_accesses, &active_pipeline)) {
        static std::atomic<uint32_t> skipped{0};
        const uint32_t count = ++skipped;
        if (std::has_single_bit(count)) {
            LOG_WARNING(Render_Metal, "Skipped {} compute dispatch(es): invalid argument buffers",
                        count);
        }
        return;
    }
    pipeline = active_pipeline;

    const auto finish_runtime_image_writes = [&]() {
        if (runtime_image_writes.mask_words == 0 || !runtime_image_writes.has_candidates ||
            runtime_image_writes.mask.buffer == nullptr) {
            return;
        }
        // Only stall the GPU thread to read back the exact write mask when at least one
        // candidate 3D image shares its guest memory with another image or is always read back.
        // Other candidates can be marked directly with zero synchronization stall.
        bool needs_exact_writes = false;
        {
            std::scoped_lock lock{m_texture_cache.mutex};
            for (const VideoCommon::ImageViewId id : runtime_image_writes.views) {
                if (id != VideoCommon::NULL_IMAGE_VIEW_ID &&
                    m_texture_cache.NeedsExactWrites(m_texture_cache.GetImageView(id).image_id)) {
                    needs_exact_writes = true;
                    break;
                }
            }
            if (!needs_exact_writes) {
                m_texture_cache.SetComputeBinding(true);
                for (const VideoCommon::ImageViewId id : runtime_image_writes.views) {
                    if (id != VideoCommon::NULL_IMAGE_VIEW_ID) {
                        m_texture_cache.MarkModification(m_texture_cache.GetImageView(id).image_id);
                    }
                }
                m_texture_cache.SetComputeBinding(false);
                return;
            }
        }
        // Images that share guest memory must see precisely the images written before their next use.
        m_scheduler.Finish();
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.SetComputeBinding(true);
        for (uint32_t word = 0; word < runtime_image_writes.mask_words; ++word) {
            uint32_t bits = 0;
            std::memcpy(&bits,
                        runtime_image_writes.mask.mapped_span.data() + word * sizeof(uint32_t),
                        sizeof(bits));
            while (bits != 0) {
                const uint32_t bit = static_cast<uint32_t>(std::countr_zero(bits));
                bits &= bits - 1;
                const VideoCommon::ImageViewId id = runtime_image_writes.views[word * 32u + bit];
                if (id != VideoCommon::NULL_IMAGE_VIEW_ID) {
                    m_texture_cache.MarkModification(m_texture_cache.GetImageView(id).image_id);
                }
            }
        }
        m_texture_cache.SetComputeBinding(false);
    };

    struct ComputePushConstants {
        Shader::Backend::SPIRV::RescalingLayout scaling{};
        std::array<uint32_t, BufferCache::MAX_WRITE_TRACK_SLOTS * 2> write_track{};
    };
    static_assert(offsetof(ComputePushConstants, write_track) ==
                  Shader::Backend::SPIRV::WRITE_TRACK_OFFSET);

    const bool compute_uses_rescaling = pipeline->GetInfo().uses_rescaling_uniform;
    const bool compute_uses_push = compute_uses_rescaling || compute_write_tracking_bytes != 0;
    const float compute_down_factor =
        m_texture_cache.IsRescaling() ? videoSettings.resolution_info.down_factor : 1.0f;
    ComputePushConstants compute_push{};
    compute_push.scaling = Shader::Backend::SPIRV::MakeGraphicsPushConstants(
                               compute_rescaling_masks, compute_down_factor,
                               Shader::Backend::SPIRV::NO_ATTACHMENT_READS, {})
                               .scaling;
    compute_push.write_track = compute_write_tracking;
    const uint32_t compute_push_size =
        compute_write_tracking_bytes != 0
            ? (Shader::Backend::SPIRV::WRITE_TRACK_OFFSET + compute_write_tracking_bytes)
            : static_cast<uint32_t>(sizeof(Shader::Backend::SPIRV::RescalingLayout));

    MTL::Size threadgroup = pipeline->GetThreadgroupSize();
    const uint32_t declared = static_cast<uint32_t>(threadgroup.width * threadgroup.height *
                                          threadgroup.depth);
    if (declared == 0) {
        return;
    }

    // indirect_buffer holds the grid of a GPU-driven dispatch, null for any other
    const auto record_dispatch = [&](MTL::Buffer* indirect_buffer, uint32_t indirect_offset,
                                     const MTL::Size& grid) {
        m_scheduler.RequestOutsideRenderPassOperationContext();
        if (m_scheduler.CurrentTick() != m_last_compute_tick ||
            m_scheduler.RecordEpoch() != m_last_compute_record_epoch) {
            m_compute_batch.Reset();
        }
        const bool need_compute_barrier =
            !m_compute_batch.IsActive() ||
            m_compute_batch.ConflictsWithDispatch(
                dispatch_accesses.Buffers(), dispatch_accesses.Images(), dispatch_accesses.untracked,
                dispatch_accesses.dynamic_image_reads);
        if (need_compute_barrier) {
            m_compute_batch.Reset();
        }
        m_compute_batch.AppendDispatch(false, 0U, dispatch_accesses.Buffers(),
                                       dispatch_accesses.Images(), dispatch_accesses.untracked,
                                       dispatch_accesses.has_image_writes,
                                       dispatch_accesses.dynamic_image_reads);

        m_scheduler.Record([pipeline, indirect_buffer, indirect_offset, grid, threadgroup, declared, argument_buffer,
                            table_argument_buffer, compute_uses_push, compute_push,
                            compute_push_size, need_compute_barrier](CommandContext& context) {
            pipeline->WaitBuilt();
            // Before any return: later dispatches count on this barrier even if this one is skipped
            ComputeEncoder encoder = context.RequestCompute(need_compute_barrier);
            if (encoder == nullptr) {
                return;
            }
            MTL::ComputePipelineState* const state = pipeline->Handle();
            if (state == nullptr) {
                return;
            }
            const uint32_t max_threads = pipeline->GetMaxTotalThreadsPerThreadgroup();
            if (declared > max_threads) {
                LOG_WARNING(Render_Metal, "Compute kernel wants {} threads per group, max is {}",
                            declared, max_threads);
                return;
            }
            encoder->setComputePipelineState(state);
            if (argument_buffer.buffer != nullptr) {
                encoder->setBuffer(argument_buffer.buffer, argument_buffer.offset,
                                   BindingMap::ARGUMENT_BUFFER_INDEX);
            }
            if (table_argument_buffer.buffer != nullptr) {
                encoder->setBuffer(table_argument_buffer.buffer, table_argument_buffer.offset,
                                   BindingMap::COMPUTE_TABLE_ARGUMENT_BUFFER_INDEX);
            }
            if (compute_uses_push) {
                encoder->setBytes(&compute_push, compute_push_size,
                                  BindingMap::COMPUTE_PUSH_CONSTANT_INDEX);
            }

            if (indirect_buffer != nullptr) {
                encoder->dispatchThreadgroups(indirect_buffer, indirect_offset, threadgroup);
            } else {
                encoder->dispatchThreadgroups(grid, threadgroup);
            }
        });
        m_last_compute_tick = m_scheduler.CurrentTick();
        m_last_compute_record_epoch = m_scheduler.RecordEpoch();
    };

    // A GPU-driven dispatch reads its grid from a buffer the GPU itself wrote,
    // the QMD's grid_dim fields are stale for one.
    const std::optional<GPUVAddr> indirect =
        Metal::Options::IndirectCompute()
            ? command.indirect_address
            : std::nullopt;
    if (indirect) {
        static constexpr VideoCommon::ObtainBufferSynchronize sync_info = VideoCommon::ObtainBufferSynchronize::FullSynchronize;
        // The arguments are only read; what the GPU wrote there must still reach the guest.
        static constexpr VideoCommon::ObtainBufferOperation post_op = VideoCommon::ObtainBufferOperation::DoNothing;
        static constexpr uint32_t DISPATCH_ARGS_SIZE = VideoCommon::IR::ComputeCommand::ArgumentBytes;
        {
            std::scoped_lock lock{m_buffer_cache.mutex};
            const auto [indirect_buffer, indirect_offset] =
                m_buffer_cache.ObtainBuffer(*indirect, DISPATCH_ARGS_SIZE, sync_info, post_op);
            if (indirect_buffer == nullptr) {
                return;
            }
            // Read later in this command buffer: an upload reordered before the dispatch
            // would replace arguments an earlier shader wrote.
            indirect_buffer->MarkUsage(indirect_offset, DISPATCH_ARGS_SIZE);
            MTL::Buffer* const handle = indirect_buffer->Handle();
            dispatch_accesses.PushBuffer(handle, indirect_offset, DISPATCH_ARGS_SIZE,
                                         indirect_buffer->CpuAddr() + indirect_offset,
                                         DISPATCH_ARGS_SIZE, false);
            record_dispatch(handle, indirect_offset, MTL::Size{});
            m_buffer_cache.CopySparseWrites();
        }
        // Released m_buffer_cache.mutex before finish_runtime_image_writes() so we
        // never invert lock order with m_texture_cache.mutex or hold it across Finish().
        dep_cmd.Commit();
        finish_runtime_image_writes();
        if (m_scheduler.CurrentTick() != bind_tick) [[unlikely]] {
            m_scheduler.Flush();
        }
        return;
    }

    const MTL::Size grid =
        MTL::Size::Make(command.grid[0], command.grid[1], command.grid[2]);
    if (grid.width == 0 || grid.height == 0 || grid.depth == 0) {
        return;
    }

    record_dispatch(nullptr, 0, grid);
    if (m_buffer_cache.HasSparseWrites()) {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.CopySparseWrites();
    }
    dep_cmd.Commit();
    finish_runtime_image_writes();
    if (m_scheduler.CurrentTick() != bind_tick) [[unlikely]] {
        m_scheduler.Flush();
    }
}

void RasterizerMetal::ResetCounter(VideoCommon::QueryType type) {
    if (m_query_cache_runtime.GetStreamerInterface(type) != nullptr) {
        m_query_cache.CounterReset(type);
    }
}

void RasterizerMetal::EnsureXfbCounterBuffer() {
    if (m_xfb_counter_buffer) {
        return;
    }
    m_xfb_counter_buffer = Adopt(m_device.GetDevice()->newBuffer(
        4 * sizeof(XfbGpuCounter), MTL::ResourceStorageModeShared));
    if (m_xfb_counter_buffer) {
        m_xfb_counter_buffer->setLabel(MTLSTR("nxemu xfb gpu counters"));
        std::memset(m_xfb_counter_buffer->contents(), 0, 4 * sizeof(XfbGpuCounter));
        m_device.AddResidentAllocation(m_xfb_counter_buffer.get());
        m_device.CommitResidency();
        // Sync any pre-existing CPU counters (e.g. from earlier classic XFB draws) on first use.
        for (uint32_t i = 0; i < 4; ++i) {
            m_xfb_gpu_counter_synced[i] = (m_xfb_bytes[i] == 0 && m_xfb_primitives[i] == 0);
        }
    }
}

void RasterizerMetal::ResetXfbGpuCounters(uint32_t stream_mask, bool reset_bytes,
                                          bool reset_primitives) {
    if (!m_xfb_counter_buffer || stream_mask == 0 || (!reset_bytes && !reset_primitives)) {
        return;
    }
    MTL::Buffer* const counter_buf = m_xfb_counter_buffer.get();
    m_scheduler.KeepAlive(counter_buf);
    m_scheduler.Record([counter_buf, stream_mask, reset_bytes,
                        reset_primitives](CommandContext& context) {
        BlitEncoder encoder = context.RequestBlit();
        if (encoder == nullptr) {
            return;
        }
        for (uint32_t s = 0; s < 4; ++s) {
            if (((stream_mask >> s) & 1u) == 0u) {
                continue;
            }
            const NS::UInteger base = s * sizeof(XfbGpuCounter);
            if (reset_bytes && reset_primitives) {
                encoder->fillBuffer(counter_buf, NS::Range::Make(base, sizeof(XfbGpuCounter)), 0);
            } else if (reset_bytes) {
                encoder->fillBuffer(counter_buf, NS::Range::Make(base, sizeof(uint64_t)), 0);
            } else {
                encoder->fillBuffer(counter_buf, NS::Range::Make(base + sizeof(uint64_t), sizeof(uint64_t)),
                                    0);
            }
        }
    });
    const uint64_t tick = m_scheduler.CurrentTick();
    for (uint32_t s = 0; s < 4; ++s) {
        if (((stream_mask >> s) & 1u) == 0u) {
            continue;
        }
        if (m_xfb_vtg_pending[s]) {
            m_xfb_vtg_tick[s] = tick;
        }
        if (reset_bytes && reset_primitives) {
            m_xfb_gpu_counter_synced[s] = true;
            m_xfb_vtg_pending[s] = false;
        }
    }
}

void RasterizerMetal::SyncCpuXfbCountersToGpu(uint32_t stream_mask) {
    if (!m_xfb_counter_buffer) {
        return;
    }
    for (uint32_t s = 0; s < 4; ++s) {
        if (((stream_mask >> s) & 1u) == 0u || m_xfb_gpu_counter_synced[s]) {
            continue;
        }
        const StagingBufferRef staging =
            m_staging_pool.Request(sizeof(XfbGpuCounter), MemoryUsage::Upload);
        if (staging.buffer == nullptr) {
            continue;
        }
        const XfbGpuCounter value{
            .bytes = m_xfb_bytes[s],
            .primitives = m_xfb_primitives[s],
        };
        std::memcpy(staging.mapped_span.data(), &value, sizeof(value));
        MTL::Buffer* const dst = m_xfb_counter_buffer.get();
        const NS::UInteger dst_offset = s * sizeof(XfbGpuCounter);
        m_scheduler.KeepAlive(staging.buffer);
        m_scheduler.KeepAlive(dst);
        m_scheduler.Record([src = staging.buffer, src_off = staging.offset, dst,
                            dst_offset](CommandContext& context) {
            BlitEncoder encoder = context.RequestBlit();
            if (encoder == nullptr) {
                return;
            }
            encoder->copyFromBuffer(src, src_off, dst, dst_offset, sizeof(XfbGpuCounter));
        });
        m_xfb_gpu_counter_synced[s] = true;
    }
}

void RasterizerMetal::BeginOrSyncXfbSession() {
    if (!maxwell3d) {
        return;
    }
    const IR::TransformFeedbackBlock& xfb = *ir_draw->transform_feedback;
    // Transform feedback that stops and starts again between two draws begins a new session
    const uint32_t session = maxwell3d->CurrentFeedback().session;
    const bool toggled = std::exchange(m_xfb_session, session) != session;
    if (!m_xfb_session_active || toggled) {
        m_xfb_session_active = true;
        m_xfb_bytes.fill(0);
        ResetXfbGpuCounters(0xFu, /*reset_bytes=*/true, /*reset_primitives=*/false);
        for (uint32_t i = 0; i < 4; ++i) {
            m_xfb_session_addr[i] = xfb.buffers[i].address;
        }
        return;
    }
    uint32_t reset_mask = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint64_t addr = xfb.buffers[i].address;
        if (addr != m_xfb_session_addr[i]) {
            m_xfb_session_addr[i] = addr;
            m_xfb_bytes[i] = 0;
            reset_mask |= 1u << i;
        }
    }
    if (reset_mask != 0) {
        ResetXfbGpuCounters(reset_mask, /*reset_bytes=*/true, /*reset_primitives=*/false);
    }
}

void RasterizerMetal::ResolvePendingVtgXfbCounters(uint32_t stream) {
    if (stream >= 4 || !m_xfb_vtg_pending[stream] || !m_xfb_counter_buffer) {
        return;
    }
    const uint64_t tick = m_xfb_vtg_tick[stream];
    if (!m_scheduler.IsFree(tick)) {
        m_scheduler.Flush();
        m_scheduler.Wait(tick);
    }
    const XfbGpuCounter counter =
        static_cast<const XfbGpuCounter*>(m_xfb_counter_buffer->contents())[stream];
    m_xfb_bytes[stream] = counter.bytes;
    m_xfb_primitives[stream] = counter.primitives;
    m_xfb_vtg_pending[stream] = false;
}

void RasterizerMetal::Query(const VideoCommon::IR::QueryCommand& command) {
    if (!gpu_memory) {
        return;
    }
    DrainPendingXfb(XfbDrain::ForGuestRead);
    if (maxwell3d != nullptr && maxwell3d->CurrentFeedback().enabled == 0) {
        m_xfb_session_active = false;
    }
    m_query_cache.CounterReport(
        command.gpu_addr, command.type, command.flags, command.payload, command.subreport,
        m_coherence_manager.DependenciesEnabled() ? m_scheduler.CurrentTick() : 0);
}

bool RasterizerMetal::HasPendingResult(DAddr addr, uint64_t size) {
    return m_query_cache.AwaitsProtectedResult(addr, size) &&
           m_query_cache.HasPendingResult(addr, size);
}

void RasterizerMetal::GpuWrittenResults(DAddr addr, uint64_t size,
                                        std::vector<std::pair<DAddr, uint64_t>>& ranges) {
    if (!m_query_cache.AwaitsProtectedResult(addr, size)) {
        return;
    }
    m_query_cache.HostSyncedResults(addr, size, ranges);
}

bool RasterizerMetal::IsCachedOnlyForQueryResults(DAddr addr, uint64_t size) const {
    const DAddr end = addr + size;
    for (DAddr page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
         page += Core::DEVICE_PAGESIZE) {
        if (!m_query_cache.HoldsResultPage(page) ||
            !m_device_memory.IsCachedOnce(page, Core::DEVICE_PAGESIZE)) {
            return false;
        }
    }
    return true;
}

void RasterizerMetal::SignalReference() {
    m_fence_manager.SignalReference();
}

void RasterizerMetal::WaitForIdle() {
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_coherence_manager.Dependencies().RecordBarrier(m_scheduler.CurrentTick());
    }
    m_query_cache.NotifyWFI();
    // A GPU *ordering* request, not a request to stall the CPU. The guest issues
    // it thousands of times a second. Ending the encoder is the ordering: Metal
    // 4 tracks no hazards, and the next encoder to open emits a queue-scope
    // barrier that waits for every prior stage. Copies and dispatches end the
    // pass anyway, so inside one only the draws' storage writes need it.
    m_scheduler.RequestDeferredFragmentBarrier();
    m_fence_manager.SignalOrdering();
}

void RasterizerMetal::FragmentBarrier() {
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_coherence_manager.Dependencies().RecordBarrier(m_scheduler.CurrentTick());
    }
    // Ending the render pass publishes both attachment writes (TBDR tile memory -> RAM)
    // and fragment storage writes before subsequent draws sample them (matches MoltenVK).
    // Skip only when the pass has neither drawn nor cleared any attachment yet.
    if (!m_scheduler.PassDrew() && m_scheduler.PassWrittenAttachments() == 0) {
        return;
    }
    m_scheduler.RequestOutsideRenderPassOperationContext();
}

void RasterizerMetal::TiledCacheBarrier() {
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_coherence_manager.Dependencies().RecordBarrier(m_scheduler.CurrentTick());
    }
    // On Apple Silicon TBDR, intra-pass attachment RMW is already hardware-ordered
    // in primitive order and TextureCache::CheckFeedbackLoop breaks the render pass
    // whenever a draw samples a render target written in the open pass. Only break on
    // storage writes when feedback-loop barriers are active to avoid dozens of wasted
    // tile store/reloads per frame.
    if (videoSettings.barrier_feedback_loops) {
        m_scheduler.RequestDeferredFragmentBarrier();
        return;
    }
    if (!m_scheduler.PassDrew()) {
        return;
    }
    m_scheduler.RequestOutsideRenderPassOperationContext();
}

void RasterizerMetal::OnChannelBound(Tegra::Control::ChannelState& channel) {
    m_query_cache_runtime.ClearGpuPredicate();
    m_query_cache.BindToChannel(channel.bind_id);
    // The shared buffer cache only rebinds streams whose dirty flag is set, and
    // this backend's vertex_bindings array is global rather than per channel, so
    // an unmarked slot keeps the previous channel's buffer.
    if (maxwell3d != nullptr) {
        Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
        flags[VideoCommon::Dirty::VertexBuffers] = true;
        for (uint32_t index = VideoCommon::Dirty::VertexBuffer0;
             index <= VideoCommon::Dirty::VertexBuffer31; ++index) {
            flags[index] = true;
        }
    }
}

void RasterizerMetal::BeforeChannelReleased(int32_t channel_id) {
    m_query_cache_runtime.ClearGpuPredicate();
    m_query_cache.EraseChannel(channel_id);
}

void RasterizerMetal::OnFrameEnd() {
    // Throttling on purpose: the wait keeps the CPU from running so far ahead
    // that single submissions grow past the GPU watchdog limit. Inert right now,
    // the wait is tied to XFB_WRITEBACK_ENABLED, so FlushWork's adaptive bound
    // is what holds submissions down.
    DrainPendingXfb(XfbDrain::Throttle);
    // After the drain, so segments it just released are stamped too. Frame end
    // is the first point at which every submission referencing one is known.
    m_transform_feedback.StampReleasedSegments();
    m_draw_counter = 0;
    m_frame_had_vertex_storage_writes = false;
    m_flush_work_counter = 0;
}

void RasterizerMetal::FlushCommands() {
    if (m_draw_counter == 0) {
        return;
    }
    m_draw_counter = 0;
    // InnerFence::Queue() already flushed the current submission before SubmitFence
    // calls FlushCommands(); skip submitting a second empty command buffer.
    if (m_last_draw_tick != m_scheduler.CurrentTick()) {
        return;
    }
    m_scheduler.FlushAtPassBoundary();
}

void RasterizerMetal::DrainPendingXfb(XfbDrain drain) {
    if (m_pending_xfb.empty() || gpu_memory == nullptr) {
        return;
    }
    // Waiting on the captures instead of Finish()ing the queue: Finish flushes
    // everything recorded and blocks on the newest tick, which in Legends Z-A
    // meant ~170 full pipeline drains a frame and left the GPU idle half the
    // time.
    const bool wait = XFB_WRITEBACK_ENABLED && drain != XfbDrain::WhenComplete;
    if (wait) {
        uint64_t latest = 0;
        for (const PendingXfbGather& pending : m_pending_xfb) {
            latest = std::max(latest, pending.tick);
        }
        m_scheduler.Wait(latest);
    }

    const MasterSemaphore& semaphore = m_scheduler.GetMasterSemaphore();
    boost::container::small_vector<const PendingXfbGather*, 32> consumed;
    for (const PendingXfbGather& pending : m_pending_xfb) {
        // Recycling a capture segment the GPU is still writing into corrupts
        // the next capture that draws it.
        if (!wait && !semaphore.IsFree(pending.tick)) {
            continue;
        }
        const uint8_t* const captured = static_cast<const uint8_t*>(pending.capture->contents());
        if (captured == nullptr) {
            m_transform_feedback.ReleaseCaptureSegment(pending.capture);
            consumed.push_back(&pending);
            continue;
        }

        // Do NOT add a value check over these floats. Screening for non-finite
        // or absurd values looked great, 97% of captures came back "dirty", one
        // component per vertex, and it was all bogus. The flagged component is a
        // 10/10/10 packed normal the shader builds with as_type<float>, whose
        // bits are *meant* to read as 9.6e37 or NaN. A capture buffer holds
        // packed integers as often as geometry.
        for (const PendingXfbGather::Destination& destination : pending.destinations) {
            if (!XFB_WRITEBACK_ENABLED) {
                break;
            }
            // Clamped to what the guest declared. The full computed span spills
            // into the next mesh's vertices.
            const uint64_t wanted = uint64_t{pending.vertices} * destination.out_stride;
            const uint32_t total_bytes = static_cast<uint32_t>(std::min(wanted, destination.guest_size));
            if (total_bytes == 0) {
                continue;
            }
            // Read-modify-write, so gaps the varyings miss survive.
            boost::container::small_vector<uint8_t, 4096> scratch(total_bytes);
            gpu_memory->ReadBlockUnsafe(destination.guest_address, scratch.data(), total_bytes);
            for (uint32_t vertex = 0; vertex < pending.vertices; ++vertex) {
                const uint8_t* const src_vertex = captured + uint64_t{vertex} * pending.capture_stride;
                uint8_t* const dst_vertex = scratch.data() + uint64_t{vertex} * destination.out_stride;
                for (const XfbCopy& copy : destination.copies) {
                    std::memcpy(dst_vertex + copy.dst_offset, src_vertex + copy.src_offset,
                                copy.components * sizeof(float));
                }
            }
            // WriteBlockUnsafe on purpose, the same bytes already reached the
            // cache buffer through the GPU gather, so no invalidation is wanted.
            gpu_memory->WriteBlockUnsafe(destination.guest_address, scratch.data(), total_bytes);
            for (const std::pair<DAddr, size_t>& range :
                 gpu_memory->GetSubmappedDeviceRange(destination.guest_address, total_bytes)) {
                m_coherence_manager.Readbacks().Record(range.first, range.second);
            }
        }
        m_transform_feedback.ReleaseCaptureSegment(pending.capture);
        consumed.push_back(&pending);
    }

    if (wait) {
        m_pending_xfb.clear();
    } else {
        std::erase_if(m_pending_xfb, [&consumed](const PendingXfbGather& pending) {
            return std::find(consumed.begin(), consumed.end(), &pending) != consumed.end();
        });
    }
}

void RasterizerMetal::FlushWork() {
    // Bounded by encoded work, not draw count: one draw can carry a capture
    // kernel, an index expansion and a gather per destination buffer.
    //
    // The bound adapts. A submission the GPU watchdog kills fails with
    // MTL4CommandQueueErrorTimeout and is *discarded*, so the frame is torn as
    // well as late. Pokemon Legends Z-A lost 18 submissions in a session at 512,
    // each running 8-50 ms, Odyssey never trips it.
    static constexpr uint32_t CHECK_MASK = 7;
    static constexpr uint32_t MIN_WORK_TO_COMMIT = 64;

    // The per-submission pass ceiling lives in Scheduler::RequestRenderPass:
    // this runs per draw, so enforcing it here would split passes mid-flight.
    if ((++m_flush_work_counter & CHECK_MASK) != CHECK_MASK) {
        return;
    }
    static constexpr uint32_t MAX_WORK_TO_COMMIT = 512;
    const MasterSemaphore& semaphore = m_scheduler.GetMasterSemaphore();
    const uint64_t tick = m_scheduler.CurrentTick();
    if (const uint32_t timeouts = semaphore.TimeoutCount(); timeouts != m_seen_timeouts) {
        m_seen_timeouts = timeouts;
        m_last_watchdog_event = std::chrono::steady_clock::now();
        m_watchdog_gpu_tick = semaphore.KnownGpuTick();
        const uint32_t reduced = std::max(m_work_to_commit / 2, MIN_WORK_TO_COMMIT);
        const uint32_t reduced_passes =
            std::max(m_scheduler.MaxPassesPerSubmission() / 2, Scheduler::MIN_PASSES_PER_SUBMISSION);
        m_scheduler.SetMaxPassesPerSubmission(reduced_passes);
        if (reduced != m_work_to_commit) {
            m_work_to_commit = reduced;
            LOG_WARNING(Render_Metal,
                        "GPU watchdog killed a submission; committing every {} work units / {} "
                        "passes now",
                        m_work_to_commit, reduced_passes);
        }
    } else if (tick != m_flush_work_tick &&
               (m_work_to_commit < MAX_WORK_TO_COMMIT ||
                m_scheduler.MaxPassesPerSubmission() < Scheduler::MAX_PASSES_PER_SUBMISSION)) {
        // Checked only once per submission while throttled so the unthrottled
        // hot path does no clock reads, and growing back requires both real
        // GPU progress and a quiet wall-clock window.
        const uint64_t gpu_tick = semaphore.KnownGpuTick();
        if (gpu_tick >= m_watchdog_gpu_tick + WATCHDOG_GROW_MIN_GPU_TICKS) {
            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            if (now - m_last_watchdog_event >= WATCHDOG_GROW_COOLDOWN) {
                // And back up again once the timeouts stop. Halving was one-way, so a
                // burst of kills ratcheted the bound to its floor and left it there for
                // the rest of the run: 256, then 128, then 64, which is 950 submissions
                // a second of pure overhead at 75% GPU occupancy with no frames to show
                // for it.
                m_last_watchdog_event = now;
                m_watchdog_gpu_tick = gpu_tick;
                m_work_to_commit = std::min(m_work_to_commit * 2, MAX_WORK_TO_COMMIT);
                const uint32_t grown_passes = std::min(m_scheduler.MaxPassesPerSubmission() * 2,
                                                  Scheduler::MAX_PASSES_PER_SUBMISSION);
                m_scheduler.SetMaxPassesPerSubmission(grown_passes);
                LOG_INFO(Render_Metal,
                         "No submission killed for a while; back to {} work units / {} passes",
                         m_work_to_commit, grown_passes);
            }
        }
    }
    // A submission since the last check, at a pass boundary we asked for, starts the count over.
    if (tick != m_flush_work_tick) {
        m_flush_work_tick = tick;
        m_flush_work_counter = 0;
        m_recorded_gpu_work = 0;
    }
    const uint32_t work = m_flush_work_counter + m_recorded_gpu_work;
    if (work < m_work_to_commit) {
        // Handing a chunk to the worker wakes it and swaps chunks under two
        // locks. Every 8 draws that cost more than the recording it saves; fewer,
        // larger hand-offs starve the GPU (256 draws: 107 -> 78 FPS).
        static constexpr uint32_t CHECKS_PER_DISPATCH = 8;
        if (++m_dispatch_checks >= CHECKS_PER_DISPATCH) {
            m_dispatch_checks = 0;
            m_scheduler.DispatchWork();
        }
        return;
    }
    // Waits for the open pass to end, unless a single pass carries enough to risk the watchdog.
    if (work < m_work_to_commit * 4) {
        m_scheduler.FlushAtPassBoundary();
        m_scheduler.DispatchWork();
        return;
    }
    m_scheduler.Flush();
    m_flush_work_counter = 0;
    m_recorded_gpu_work = 0;
}

bool RasterizerMetal::HasDrawTransformFeedback() {
    // Gated on this backend's XFB emulation, not a device feature: with it off
    // nothing fills the capture buffer, so macro.cpp's CPU fallback is better.
    return Metal::Options::TransformFeedback();
}


bool RasterizerMetal::AccelerateConditionalRendering() {
    m_query_cache_runtime.ClearGpuPredicate();
    if (!maxwell3d || !gpu_memory) {
        return false;
    }
    const VideoCommon::IR::Predicate predicate = maxwell3d->CurrentPredicate();
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        RecordPredicateAccess(predicate);
    }
    gpu_memory->FlushCaching();
    m_query_cache_runtime.SetCurrentPredicate(predicate);
    return m_query_cache.AccelerateHostConditionalRendering();
}

bool RasterizerMetal::TryFlushQueryResults(DAddr addr, uint64_t size) {
    return m_query_cache.TryWriteResults(addr, size);
}

MTL::Texture* RasterizerMetal::GetFramebufferTexture(const Tegra::FramebufferConfig& config,
                                                     uint32_t* unscaled_width, uint32_t* unscaled_height) {
    // Already a device address - do not run it through GpuToCpuAddress.
    const DAddr framebuffer_addr = config.address + config.offset;
    if (framebuffer_addr == 0) {
        return nullptr;
    }

    std::scoped_lock lock{m_texture_cache.mutex};
    const auto [image_view, is_scaled] =
        m_texture_cache.TryFindFramebufferImageView(config, framebuffer_addr);
    if (image_view == nullptr) {
        return nullptr;
    }
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_texture_cache.RecordPresentAccess(m_scheduler.CurrentTick(), *image_view);
    }

    // Reported so the caller can normalise the crop, which is in GUEST pixels.
    // The handle is the shader-visible view, not RenderTarget(): the shared
    // cache swizzles w_source to OneFloat for an opaque framebuffer, and
    // RenderTarget() carries no swizzle (Metal will not render into a swizzled
    // view) so it would hand the compositor the guest's real alpha.
    if (unscaled_width != nullptr) {
        *unscaled_width = image_view->size.width;
    }
    if (unscaled_height != nullptr) {
        *unscaled_height = image_view->size.height;
    }
    return image_view->Handle(Shader::TextureType::Color2D);
}

} // namespace Metal
