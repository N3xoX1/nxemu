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
#include "yuzu_common/logging/log.h"
#include "common/scope_exit.h"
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
#include "yuzu_video_core/renderer_vulkan/descriptor_lookup.h"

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
// AccelerateDMA
// ---------------------------------------------------------------------------

AccelerateDMA::AccelerateDMA(BufferCache& buffer_cache_, TextureCache& texture_cache_,
                             Scheduler& scheduler_)
    : buffer_cache{buffer_cache_}, texture_cache{texture_cache_}, scheduler{scheduler_} {}

bool AccelerateDMA::BufferCopy(const VideoCommon::IR::BufferCopyCommand& command) {
    const auto& [start_address, end_address, amount] = command;
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    if (!buffer_cache.AcceptsDMACopy(start_address, end_address, amount)) {
        // MaxwellDMA copies it through tracked writes, which notify the texture cache
        return false;
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.DeferBoundaryFlush(true);
    SCOPE_EXIT {
        scheduler.DeferBoundaryFlush(false);
    };
    // Before the copy writes guest memory: images it covers in part publish their other bytes
    texture_cache.NotifyUnsafeWrite(end_address, amount, VideoCommon::NULL_IMAGE_ID, true);
    return buffer_cache.DMACopy(start_address, end_address, amount);
}

bool AccelerateDMA::BufferClear(const VideoCommon::IR::BufferClearCommand& command) {
    const auto& [src_address, amount, value] = command;
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    if (!buffer_cache.AcceptsDMAClear(src_address, amount)) {
        // MaxwellDMA writes through tracked guest memory, which notifies the texture cache
        return false;
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.DeferBoundaryFlush(true);
    SCOPE_EXIT {
        scheduler.DeferBoundaryFlush(false);
    };
    texture_cache.NotifyUnsafeWrite(src_address, amount * sizeof(uint32_t),
                                    VideoCommon::NULL_IMAGE_ID, true);
    return buffer_cache.DMAClear(src_address, amount, value);
}

template <bool IS_IMAGE_UPLOAD>
bool AccelerateDMA::DmaBufferImageCopy(const VideoCommon::IR::ImageCopy& copy_info,
                                       const VideoCommon::IR::BufferOperand& buffer_operand,
                                       const VideoCommon::IR::ImageOperand& image_operand) {
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.DeferBoundaryFlush(true);
    SCOPE_EXIT {
        scheduler.DeferBoundaryFlush(false);
    };
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    const VideoCommon::ImageId image_id =
        texture_cache.DmaImageId(copy_info, image_operand, IS_IMAGE_UPLOAD);
    if (image_id == VideoCommon::NULL_IMAGE_ID) {
        return false;
    }
    const uint64_t full_buffer_size = static_cast<uint64_t>(buffer_operand.pitch) * buffer_operand.height;
    if (full_buffer_size == 0 || full_buffer_size > (std::numeric_limits<uint32_t>::max)()) {
        return false;
    }
    const uint32_t buffer_size = static_cast<uint32_t>(full_buffer_size);
    const uint32_t required_alignment =
        IS_IMAGE_UPLOAD ? 1U : VideoCore::Surface::BytesPerBlock(texture_cache.ImageFormat(image_id));
    if (!buffer_cache.CanObtainContinuousBuffer(buffer_operand.address, buffer_size,
                                                required_alignment)) {
        return false;
    }
    if constexpr (!IS_IMAGE_UPLOAD) {
        // Before ObtainBuffer reads guest memory into the buffer: the copy writes rows with
        // padding between them, and the buffer writes all of it back.
        texture_cache.NotifyUnsafeWrite(buffer_operand.address, buffer_size, image_id, false);
    }
    constexpr VideoCommon::ObtainBufferSynchronize sync_info = VideoCommon::ObtainBufferSynchronize::FullSynchronize;
    const VideoCommon::ObtainBufferOperation post_op = IS_IMAGE_UPLOAD ? VideoCommon::ObtainBufferOperation::DoNothing
                                         : VideoCommon::ObtainBufferOperation::MarkAsWritten;
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(buffer_operand.address, buffer_size, sync_info, post_op);
    if (buffer == nullptr) {
        return false;
    }
    buffer->MarkUsage(offset, buffer_size);
    buffer->MarkGpuCopy();

    const auto [image, copy] = texture_cache.DmaBufferImageCopy(
        copy_info, buffer_operand, image_operand, image_id, IS_IMAGE_UPLOAD);
    const std::span copy_span{&copy, 1};

    if constexpr (IS_IMAGE_UPLOAD) {
        texture_cache.PrepareImage(image_id, true, false);
        image->UploadMemory(buffer->Handle(), offset, copy_span);
    } else {
        // A buffer other than the checked one can hold the range: the copy needs a texel
        // aligned offset
        if (offset % VideoCore::Surface::BytesPerBlock(image->info.format) != 0) {
            return false;
        }
        texture_cache.DownloadImageIntoBuffer(image, buffer->Handle(), offset, copy_span);
    }
    if (buffer_cache.DependenciesEnabled()) [[unlikely]] {
        texture_cache.RecordImageTransferAccesses(scheduler.CurrentTick(), image_id, *image,
                                                  copy.image_subresource, buffer_operand.address,
                                                  buffer_size, IS_IMAGE_UPLOAD);
    }
    return true;
}

bool AccelerateDMA::ImageToBuffer(const VideoCommon::IR::ImageCopy& copy_info,
                                  const VideoCommon::IR::ImageOperand& image_operand,
                                  const VideoCommon::IR::BufferOperand& buffer_operand) {
    return DmaBufferImageCopy<false>(copy_info, buffer_operand, image_operand);
}

bool AccelerateDMA::BufferToImage(const VideoCommon::IR::ImageCopy& copy_info,
                                  const VideoCommon::IR::BufferOperand& buffer_operand,
                                  const VideoCommon::IR::ImageOperand& image_operand) {
    return DmaBufferImageCopy<true>(copy_info, buffer_operand, image_operand);
}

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
      m_fence_manager{*this,        gpu,           m_texture_cache,
                      m_buffer_cache, m_query_cache, scheduler},
      m_accelerate_dma{m_buffer_cache, m_texture_cache, scheduler} {
    m_query_cache.BindOcclusionState(&m_scheduler, &m_last_occlusion_tick,
                                     &m_pending_occlusion_count, &m_occlusion_needs_fence);
    MasterSemaphore& master_semaphore = m_scheduler.GetMasterSemaphore();
    m_lifetime_manager.BindQueueAtomics(
        VideoCommon::QueueId::Graphics, master_semaphore.CurrentTickPtr(),
        master_semaphore.KnownGpuTickPtr(), [&master_semaphore]() -> uint64_t {
            master_semaphore.Refresh();
            return master_semaphore.KnownGpuTick();
        });
    m_texture_cache.SetLifetimeManager(&m_lifetime_manager);
    m_buffer_cache.SetLifetimeManager(&m_lifetime_manager);
    m_fence_manager.SetLifetimeManager(&m_lifetime_manager);
    m_texture_cache.SetCoherenceManager(&m_coherence_manager, m_coherence_mode);
    if (m_coherence_mode != VideoCommon::Coherence::ManagerMode::Off ||
        m_coherence_manager.DependenciesEnabled()) {
        m_device_memory.SetCoherenceManager(&m_coherence_manager);
    }
}

RasterizerMetal::~RasterizerMetal() {
    m_device_memory.SetCoherenceManager(nullptr);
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
                BeginPassVisibility(slice_pass);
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
                    BeginPassVisibility(slice_pass);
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
            BeginPassVisibility(pass);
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
    BeginPassVisibility(pass);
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

void RasterizerMetal::SetDrawBlocks(const IR::DrawBlocks* blocks) {
    ir_draw = blocks;
    m_buffer_cache.ir_draw = blocks;
    m_texture_cache.ir_draw = blocks;
    m_pipeline_cache.ir_draw = blocks;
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
        m_buffer_cache.BindComputeStorageBuffer(qmd, ssbo_index, desc.cbuf_index, desc.cbuf_offset,
                                                desc.is_written, desc.untracked_writes_only);
        ++ssbo_index;
    }

    // A descriptor can name a constant buffer the launch descriptor never
    // enabled, whose address walks into unmapped guest memory.
    const auto cbuf_enabled = [&](uint32_t index) {
        return qmd.Enabled(index);
    };
    Vulkan::DescriptorCbufReader<8> cbuf_reader;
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
            views.push_back({handle.first});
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
        size_t index = 0;
        const auto bind = [&](uint32_t count, bool is_image, bool is_written,
                              Shader::ImageFormat declared) {
            for (uint32_t element = 0; element < count; ++element) {
                const VideoCommon::ImageViewId id = views[texel_view_it++].id;
                if (id) {
                    ImageView& view = m_texture_cache.GetImageView(id);
                    m_buffer_cache.BindComputeTextureBuffer(index, view.gpu_addr,
                                                            view.BufferSize(),
                                                            TexelBufferFormat(view.format, is_image,
                                                                              declared),
                                                            is_written);
                } else {
                    // Unreachable today, FillImageViews always assigns an id.
                    static std::atomic<uint32_t> reported{0};
                    if (reported++ < 4) {
                        LOG_ERROR(Render_Metal,
                                  "Texel buffer slot {} has no view; later bindings will shift",
                                  index);
                    }
                }
                ++index;
            }
        };
        for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
            bind(desc.count, false, false, Shader::ImageFormat::Typeless);
        }
        for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
            bind(desc.count, true, desc.is_written, desc.format);
        }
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

    const std::span<MTL::Texture* const> texel_views = m_buffer_cache_runtime.GetTexelViews();
    MTL::Texture* const null_texel = m_buffer_cache_runtime.GetNullTexelView();
    size_t texel_it = 0;
    const auto next_texel = [&]() -> MTL::Texture* {
        MTL::Texture* const view = texel_it < texel_views.size() ? texel_views[texel_it++] : nullptr;
        return view != nullptr ? view : null_texel;
    };

    RescalingMaskBuilder rescaling{};

    size_t view_it = 0;
    size_t sampler_it = 0;
    for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
        for (uint32_t element = 0; element < desc.count; ++element) {
            ++view_it;
            // Read view, then the view with the guest's size.
            m_argument_buffer.AddImage(next_texel(), false);
            m_argument_buffer.AddImage(next_texel(), false);
        }
    }
    for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
        for (uint32_t element = 0; element < desc.count; ++element) {
            ++view_it;
            m_argument_buffer.AddImage(next_texel(), desc.is_written);
            m_argument_buffer.AddImage(next_texel(), desc.is_written);
        }
    }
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
    for (const Shader::ImageDescriptor& desc : info.image_descriptors) {
        bool desc_rescaled = false;
        MTL::Texture* const null_img = null_view.Handle(desc.type);
        for (uint32_t element = 0; element < desc.count; ++element) {
            const VideoCommon::ImageViewId id = views[view_it++].id;
            MTL::Texture* image = nullptr;
            if (id) {
                ImageView& view = m_texture_cache.GetImageView(id);
                if (desc.is_written && !desc.is_direct) {
                    m_texture_cache.MarkModification(view.image_id);
                }
                if (track_rescaling) {
                    desc_rescaled |= m_texture_cache.IsRescaling(view);
                }
                image = view.StorageView(desc.type, desc.format);
            }
            m_argument_buffer.AddImage(image != nullptr ? image : null_img, desc.is_written);
        }
        if (track_rescaling) {
            rescaling.PushImage(desc_rescaled);
        }
    }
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
            out_accesses.PushImage(image_id.index, vw.blacklist);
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
    const auto scale = [](bool rescaling, auto value) {
        const int32_t dim = static_cast<int32_t>(value);
        return rescaling ? videoSettings.resolution_info.ScaleUp(dim) : dim;
    };

    const VideoCommon::Region2D dst_region{
        VideoCommon::Offset2D{scale(dst_rescaling, state.dst_x0),
                              scale(dst_rescaling, state.dst_y0)},
        VideoCommon::Offset2D{scale(dst_rescaling, state.dst_x1),
                              scale(dst_rescaling, state.dst_y1)},
    };
    const VideoCommon::Region2D src_region{
        VideoCommon::Offset2D{scale(src_rescaling, state.src_x0),
                              scale(src_rescaling, state.src_y0)},
        VideoCommon::Offset2D{scale(src_rescaling, state.src_x1),
                              scale(src_rescaling, state.src_y1)},
    };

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

    m_blit_image.BlitColor(dst, src, dst_region, src_region,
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
    if (m_gpu_predicate.active && m_gpu_predicate.engine == maxwell3d) {
        if (m_gpu_predicate.cpu_resolved) {
            if (!m_gpu_predicate.cpu_result) {
                return;
            }
        } else if (!m_gpu_predicate.from_buffer && m_scheduler.IsFree(m_gpu_predicate.wait_tick)) {
            if (!EvaluateGpuPredicateOnCpu()) {
                return;
            }
        } else if (m_buffer_cache_runtime.GetIndexPass().HasConditionalDraw()) {
            // Evaluate the conditional clear on the GPU via an indirect 3-vertex
            // drawn clear instead of stalling the CPU with ReadBlock()/Scheduler::Wait().
            if (m_gpu_predicate.wait_tick >= m_scheduler.CurrentTick()) {
                m_scheduler.Flush();
            }
            const PatchedIndirect cond_args =
                MakePredicatedDraw(DrawParams{.num_instances = 1, .num_vertices = 3});
            if (cond_args.valid) {
                cond_indirect_buffer = cond_args.buffer;
                cond_indirect_offset = cond_args.offset;
            } else if (!EvaluateGpuPredicateOnCpu()) {
                return;
            }
        } else if (!EvaluateGpuPredicateOnCpu()) {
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
            m_scheduler.RequestOutsideRenderPassOperationContext();
            if (m_scheduler.CurrentTick() != m_last_compute_tick ||
                m_scheduler.RecordEpoch() != m_last_compute_record_epoch) {
                m_compute_batch.Reset();
            }
            const bool need_compute_barrier =
                !m_compute_batch.IsActive() ||
                m_compute_batch.ConflictsWithDispatch(
                    dispatch_accesses.Buffers(), dispatch_accesses.Images(),
                    dispatch_accesses.untracked, dispatch_accesses.dynamic_image_reads);
            if (need_compute_barrier) {
                m_compute_batch.Reset();
            }
            m_compute_batch.AppendDispatch(false, 0U, dispatch_accesses.Buffers(),
                                           dispatch_accesses.Images(), dispatch_accesses.untracked,
                                           dispatch_accesses.has_image_writes,
                                           dispatch_accesses.dynamic_image_reads);
            m_scheduler.Record([pipeline, threadgroup, declared, handle, indirect_offset,
                                argument_buffer, table_argument_buffer, compute_uses_push,
                                compute_push, compute_push_size,
                                need_compute_barrier](CommandContext& context) {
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
                    LOG_WARNING(Render_Metal,
                                "Compute kernel wants {} threads per group, max is {}", declared,
                                max_threads);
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
                encoder->dispatchThreadgroups(handle, indirect_offset, threadgroup);
            });
            m_last_compute_tick = m_scheduler.CurrentTick();
            m_last_compute_record_epoch = m_scheduler.RecordEpoch();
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

    m_scheduler.Record([pipeline, grid, threadgroup, declared, argument_buffer,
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

        encoder->dispatchThreadgroups(grid, threadgroup);
    });
    m_last_compute_tick = m_scheduler.CurrentTick();
    m_last_compute_record_epoch = m_scheduler.RecordEpoch();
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
    switch (type) {
    case VideoCommon::QueryType::ZPassPixelCount64:
        // The sum restarts from the next slot a counting draw claims.
        m_visibility_first = m_visibility_next;
        m_visibility_current = ~0ull;
        break;
    case VideoCommon::QueryType::StreamingByteCount:
        m_xfb_bytes.fill(0);
        ResetXfbGpuCounters(0xFu, /*reset_bytes=*/true, /*reset_primitives=*/false);
        break;
    case VideoCommon::QueryType::StreamingPrimitivesSucceeded:
    case VideoCommon::QueryType::StreamingPrimitivesNeeded:
        // Both, or Needed - Succeeded goes non-zero, which guests read as
        // capture overflow.
        m_xfb_primitives.fill(0);
        ResetXfbGpuCounters(0xFu, /*reset_bytes=*/false, /*reset_primitives=*/true);
        break;
    default:
        break;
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
    const bool toggled = maxwell3d->dirty.flags[Dirty::XfbSession];
    maxwell3d->dirty.flags[Dirty::XfbSession] = false;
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

void RasterizerMetal::EnsureVisibilityBuffer() {
    if (m_visibility_buffer) {
        return;
    }
    m_visibility_buffer = Adopt(m_device.GetDevice()->newBuffer(
        VISIBILITY_SLOTS * sizeof(uint64_t), MTL::ResourceStorageModeShared));
    if (m_visibility_buffer) {
        m_visibility_buffer->setLabel(MTLSTR("nxemu occlusion counts"));
        std::memset(m_visibility_buffer->contents(), 0, VISIBILITY_SLOTS * sizeof(uint64_t));
        m_visibility_slot_tick.assign(VISIBILITY_SLOTS, 0);
        // Nothing is implicitly resident on Metal 4, and this is created here
        // rather than through MemoryAllocator, which handles residency itself.
        m_device.AddResidentAllocation(m_visibility_buffer.get());
        m_device.CommitResidency();
    }
}

void RasterizerMetal::BeginPassVisibility(RenderPassState& pass) {
    // Named by every pass once the title has counted, not only while counting is on: a pass
    // with a visibility buffer can't continue one without it, so following the guest's
    // zpass_pixel_count_enable toggles ended a render pass at each one.
    if (!m_occlusion_used) {
        return;
    }
    EnsureVisibilityBuffer();
    pass.visibility_buffer = m_visibility_buffer.get();
}

uint32_t RasterizerMetal::CountingSlot() {
    const uint64_t pass = m_scheduler.PassSerial();
    if (m_visibility_current != ~0ull && m_visibility_current_pass == pass) {
        return static_cast<uint32_t>(m_visibility_current % VISIBILITY_SLOTS);
    }
    const uint64_t slot = m_visibility_next++;
    const uint32_t index = static_cast<uint32_t>(slot % VISIBILITY_SLOTS);
    // The ring came round: the pass that last wrote this slot, and the query reading it,
    // must be done first. 16k ranges is several frames even in heavy titles.
    if (slot >= VISIBILITY_SLOTS) {
        ResolveOcclusionQueries(false);
        bool pending;
        {
            std::scoped_lock lock{m_occlusion_mutex};
            pending = !m_pending_occlusion.empty() &&
                      m_pending_occlusion.front().first_slot + VISIBILITY_SLOTS <= slot;
        }
        if (pending) {
            ResolveOcclusionQueries(true);
        }
        const uint64_t slot_tick = m_visibility_slot_tick[index];
        if (!m_scheduler.IsFree(slot_tick)) {
            // Wait explicitly even when m_pending_occlusion is empty: a counting pass
            // whose query was never issued may still be writing this slot on the GPU.
            m_scheduler.Wait(slot_tick);
            ResolveOcclusionQueries(false);
        }
    }
    m_visibility_slot_tick[index] = m_scheduler.CurrentTick();
    // Metal only writes the slot if a draw counts into it, and overwrites it at the end
    // of the pass, so it starts from zero for this range.
    static_cast<uint64_t*>(m_visibility_buffer->contents())[index] = 0;
    m_visibility_current = slot;
    m_visibility_current_pass = pass;
    return index;
}

void RasterizerMetal::ResolveOcclusionQueries(bool wait) {
    if (m_pending_occlusion_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    if (wait) {
        uint64_t last = 0;
        {
            std::scoped_lock lock{m_occlusion_mutex};
            if (!m_pending_occlusion.empty()) {
                last = m_pending_occlusion.back().tick;
            }
        }
        if (last != 0 && !m_scheduler.IsFree(last)) {
            // Never hold m_occlusion_mutex across a blocking GPU wait.
            m_scheduler.Wait(last);
        }
    }

    // Serialize ordered retirement without holding m_occlusion_mutex across guest writes
    // or ProtectResult, while keeping entries visible in m_pending_occlusion until
    // their writes have landed in guest RAM. Release m_occlusion_resolve_mutex BEFORE
    // acquiring m_buffer_cache.mutex so ResolveOcclusionQueries never inverts lock order
    // against DrawImpl (which holds m_buffer_cache.mutex when calling CountingSlot).
    std::unique_lock resolve_lock{m_occlusion_resolve_mutex};
    boost::container::small_vector<PendingOcclusion, 16> ready;
    {
        std::scoped_lock lock{m_occlusion_mutex};
        for (const PendingOcclusion& query : m_pending_occlusion) {
            // In order: a later answer must not land before an earlier one.
            if (!m_scheduler.IsFree(query.tick)) {
                break;
            }
            ready.push_back(query);
        }
    }
    if (ready.empty()) {
        return;
    }

    const uint64_t* const slots = static_cast<const uint64_t*>(m_visibility_buffer->contents());
    for (const PendingOcclusion& query : ready) {
        if (query.invalidated) {
            continue;
        }
        uint64_t total = 0;
        for (uint64_t slot = query.first_slot; slot < query.end_slot; ++slot) {
            total += slots[slot % VISIBILITY_SLOTS];
        }
        if (query.has_timeout) {
            query.memory->Write<uint64_t>(query.gpu_addr + 8, m_gpu.GetTicks());
            query.memory->Write<uint64_t>(query.gpu_addr, total);
        } else {
            query.memory->Write<uint32_t>(query.gpu_addr, static_cast<uint32_t>(total));
        }
        if (query.pending) [[unlikely]] {
            RecordPublishedQuery(*query.memory, query.gpu_addr, query.has_timeout, query.tick,
                                 query.mapping_gen, query.gpu_mapping_gen);
        }
    }
    {
        std::scoped_lock lock{m_occlusion_mutex};
        const size_t erase_count = std::min(ready.size(), m_pending_occlusion.size());
        m_pending_occlusion.erase(m_pending_occlusion.begin(),
                                  m_pending_occlusion.begin() + erase_count);
        m_pending_occlusion_count.store(static_cast<uint32_t>(m_pending_occlusion.size()),
                                        std::memory_order_release);
    }
    resolve_lock.unlock();
    {
        // Notify BufferCache of newly published occlusion results ONLY on 4 KiB pages that
        // have no live GPU writes (marking a GPU-modified page CPU-modified would clobber
        // neighboring GPU-written vertex/indirect data sharing that page).
        bool any_cpu_sync = false;
        for (const PendingOcclusion& query : ready) {
            if (!query.invalidated && query.device_addr != 0) {
                any_cpu_sync = true;
                break;
            }
        }
        if (any_cpu_sync) {
            std::scoped_lock lock{m_buffer_cache.mutex};
            for (const PendingOcclusion& query : ready) {
                if (query.invalidated || query.device_addr == 0) {
                    continue;
                }
                const uint64_t bytes = query.has_timeout ? 16u : 4u;
                if (!m_buffer_cache.IsRegionRegistered(query.device_addr, bytes)) {
                    continue;
                }
                const DAddr aligned_start =
                    Common::AlignDown(query.device_addr, Core::DEVICE_PAGESIZE);
                const DAddr aligned_end =
                    Common::AlignUp(query.device_addr + bytes, Core::DEVICE_PAGESIZE);
                if (!m_buffer_cache.IsRegionGpuModified(aligned_start,
                                                        aligned_end - aligned_start)) {
                    m_buffer_cache.InvalidateMemory(query.device_addr, bytes);
                }
            }
        }
    }
    for (const PendingOcclusion& query : ready) {
        if (query.protected_result) {
            ProtectResult(query.device_addr, query.has_timeout ? 16 : 4, -1);
        }
    }
}

void RasterizerMetal::InvalidatePendingOcclusion(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0 ||
        m_pending_occlusion_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::scoped_lock lock{m_occlusion_mutex};
    for (PendingOcclusion& query : m_pending_occlusion) {
        if (query.device_addr == 0) {
            continue;
        }
        const uint64_t query_size = query.has_timeout ? 16u : 4u;
        if (query.device_addr < addr + size && addr < query.device_addr + query_size) {
            query.invalidated = true;
        }
    }
}

void RasterizerMetal::ResolveOcclusionQueriesAt(GPUVAddr gpu_addr, uint64_t size) {
    uint64_t tick = 0;
    {
        std::scoped_lock lock{m_occlusion_mutex};
        for (const PendingOcclusion& query : m_pending_occlusion) {
            if (query.invalidated) {
                continue;
            }
            const uint64_t query_size = query.has_timeout ? 16 : 4;
            if (query.gpu_addr < gpu_addr + size && gpu_addr < query.gpu_addr + query_size) {
                tick = std::max(tick, query.tick);
            }
        }
    }
    if (tick == 0) {
        return;
    }
    m_scheduler.Wait(tick);
    ResolveOcclusionQueries(false);
}

void RasterizerMetal::RecordPublishedQuery(Tegra::MemoryManager& memory, GPUVAddr addr,
                                          bool timeout, uint64_t tick, uint64_t mapping_gen,
                                          uint64_t gpu_mapping_gen) {
    namespace C = VideoCommon::Coherence;
    C::PhysicalDependencyTracker& deps = m_coherence_manager.Dependencies();
    C::ScopedDependencyCommand cmd(&deps, {.kind = C::CommandClass::Query, .tick = tick,
                                           .mapping_gen = mapping_gen,
                                           .gpu_mapping_gen = gpu_mapping_gen});
    deps.AddGuestAccess(memory, m_device_memory, addr, timeout ? 16 : 4, C::AccessIntent::Write,
                        C::AccessStage::Query, {.domain = C::ResourceDomain::Query});
}

void RasterizerMetal::Query(const VideoCommon::IR::QueryCommand& command) {
    const auto& [gpu_addr, type, flags, payload, subreport] = command;
    if (!gpu_memory) {
        return;
    }
    DrainPendingXfb(XfbDrain::ForGuestRead);
    namespace C = VideoCommon::Coherence;
    const bool tracking = m_coherence_manager.DependenciesEnabled();
    const uint64_t mapping_gen = tracking ? m_coherence_manager.MappingGeneration() : 0;
    const uint64_t gpu_gen = tracking ? gpu_memory->MappingGeneration() : 0;
    const C::PhysicalDependencyTracker::Publication pending =
        tracking ? m_coherence_manager.Dependencies().BeginHostPublication() : nullptr;
    // An answer must always be written or the guest deadlocks on the semaphore.
    // With no query cache it cannot be truthful, so it errs large: zero makes a
    // title conclude an object is hidden and stop submitting it.
    if (maxwell3d != nullptr && !maxwell3d->IsTransformFeedbackEnabled()) {
        m_xfb_session_active = false;
    }
    uint64_t answer;
    switch (type) {
    case VideoCommon::QueryType::Payload:
        answer = static_cast<uint64_t>(payload);
        break;
    case VideoCommon::QueryType::StreamingPrimitivesNeededMinusSucceeded:
    case VideoCommon::QueryType::TotalStreamingPrimitivesNeededMinusSucceeded:
        // The XFB overflow check, and zero is the truthful answer. The generic
        // max() below reads as "everything overflowed", after which the guest
        // stops issuing capture batches entirely.
        answer = 0;
        break;
    case VideoCommon::QueryType::StreamingPrimitivesSucceeded:
    case VideoCommon::QueryType::StreamingPrimitivesNeeded:
        ResolvePendingVtgXfbCounters(subreport & 3);
        answer = m_xfb_primitives[subreport & 3];
        break;
    case VideoCommon::QueryType::StreamingByteCount:
        ResolvePendingVtgXfbCounters(subreport & 3);
        answer = m_xfb_bytes[subreport & 3];
        break;
    case VideoCommon::QueryType::ZPassPixelCount64:
        if (m_occlusion_used) {
            // Answered once the submission holding its passes completes, never with a
            // wait: the next fence that retires or the next query publishes it.
            ResolveOcclusionQueries(false);
            const uint64_t first = m_visibility_first;
            const uint64_t end = m_visibility_next;
            // Later draws count into a new range, this one is closed.
            m_visibility_current = ~0ull;
            if (first == end) {
                answer = 0;
                break;
            }
            const bool timeout = True(flags & VideoCommon::QueryPropertiesFlags::HasTimeout);
            const DAddr device_addr = gpu_memory->GpuToCpuAddress(gpu_addr).value_or(0);
            const uint64_t full_query_bytes = timeout ? 16u : 4u;
            if (device_addr != 0) {
                InvalidatePendingOcclusion(device_addr, full_query_bytes);
            }
            const uint64_t last_slot_tick = m_visibility_slot_tick[(end - 1) % VISIBILITY_SLOTS];
            const uint64_t current_tick = m_scheduler.CurrentTick();
            const uint64_t query_tick = (last_slot_tick != 0 && last_slot_tick <= current_tick)
                                       ? last_slot_tick
                                       : current_tick;
            // Fast path: if the counting submission already finished on the GPU, publish
            // immediately on the CPU + inline into BufferCache without queueing a pending entry.
            if (m_visibility_buffer && m_scheduler.IsFree(query_tick)) {
                const uint64_t* const slots = static_cast<const uint64_t*>(m_visibility_buffer->contents());
                uint64_t total = 0;
                for (uint64_t slot = first; slot < end; ++slot) {
                    total += slots[slot % VISIBILITY_SLOTS];
                }
                answer = total;
                break;
            }
            const bool protect_result =
                device_addr != 0 && m_device_memory.ProtectsQueryResults();
            // Serialize with ResolveOcclusionQueries (same lock order: resolve_mutex ->
            // occlusion_mutex -> ProtectResult) so a fast GPU completion cannot retire the
            // query and call ProtectResult(-1) before ProtectResult(+1) runs.
            {
                std::scoped_lock resolve_lock{m_occlusion_resolve_mutex};
                {
                    std::scoped_lock lock{m_occlusion_mutex};
                    m_pending_occlusion.push_back({query_tick, first, end, gpu_addr, gpu_memory,
                                                   timeout, device_addr, protect_result, false,
                                                   pending, mapping_gen, gpu_gen});
                    m_pending_occlusion_count.store(static_cast<uint32_t>(m_pending_occlusion.size()),
                                                    std::memory_order_release);
                    m_last_occlusion_tick.store(query_tick, std::memory_order_release);
                    m_occlusion_needs_fence.store(true, std::memory_order_release);
                }
                if (protect_result) {
                    ProtectResult(device_addr, timeout ? 16 : 4, 1);
                }
            }
            if (device_addr != 0) {
                // So engine reads of guest memory (DMA, inline copies, macros) wait for it.
                m_device_memory.RegisterFlushCacheRegion(device_addr, timeout ? 16 : 4,
                                                         CacheType::QueryCache);
            }
            m_fence_manager.SyncOperation([this] { ResolveOcclusionQueries(false); });
            return;
        }
        // No counting draw has occurred yet: truthful pixel count is 0, not UINT32_MAX.
        answer = 0;
        break;
    default:
        answer = std::numeric_limits<uint32_t>::max();
        break;
    }

    const bool has_timeout = True(flags & VideoCommon::QueryPropertiesFlags::HasTimeout);
    Tegra::MemoryManager* const memory = gpu_memory;
    const auto publish = [this, memory, gpu_addr, answer, has_timeout, pending, mapping_gen,
                          gpu_gen, tick = tracking ? m_scheduler.CurrentTick() : 0] {
        if (has_timeout) {
            const uint64_t ticks = m_gpu.GetTicks();
            memory->Write<uint64_t>(gpu_addr + 8, ticks);
            memory->Write<uint64_t>(gpu_addr, answer);
        } else {
            memory->Write<uint32_t>(gpu_addr, static_cast<uint32_t>(answer));
        }
        if (pending) [[unlikely]] {
            RecordPublishedQuery(*memory, gpu_addr, has_timeout, tick, mapping_gen, gpu_gen);
        }
    };
    if (type != VideoCommon::QueryType::Payload) {
        const DAddr device_addr = memory->GpuToCpuAddress(gpu_addr).value_or(0);
        const uint64_t full_bytes = has_timeout ? 16u : 4u;
        if (device_addr != 0) {
            InvalidatePendingOcclusion(device_addr, full_bytes);
        }
        publish();
        if (device_addr != 0) {
            const uint32_t sync_bytes = has_timeout ? 8u : 4u;
            std::array<uint8_t, 8> raw{};
            if (has_timeout) {
                std::memcpy(raw.data(), &answer, sizeof(uint64_t));
            } else {
                const uint32_t ans32 = static_cast<uint32_t>(answer);
                std::memcpy(raw.data(), &ans32, sizeof(uint32_t));
            }
            std::scoped_lock lock{m_buffer_cache.mutex};
            if (m_buffer_cache.IsRegionRegistered(device_addr, sync_bytes) &&
                !m_buffer_cache.InlineMemory(device_addr, sync_bytes,
                                             std::span<const uint8_t>{raw.data(), sync_bytes})) {
                const DAddr aligned_start = Common::AlignDown(device_addr, Core::DEVICE_PAGESIZE);
                const DAddr aligned_end =
                    Common::AlignUp(device_addr + sync_bytes, Core::DEVICE_PAGESIZE);
                if (!m_buffer_cache.IsRegionGpuModified(aligned_start,
                                                        aligned_end - aligned_start)) {
                    m_buffer_cache.InvalidateMemory(device_addr, sync_bytes);
                }
            }
        }
        return;
    }
    // Like the query cache's fast payloads: the guest reads what the GPU wrote as soon as it
    // sees the semaphore, so pending readbacks are submitted first, and a payload is held
    // behind a fence only when they cannot be. Vulkan holds a semaphore neither behind
    // pending occlusion queries nor behind texture downloads: doing so here delayed the
    // guest's semaphores, and Tears of the Kingdom drew shadows, clouds and light wrong for
    // single frames.
    const DAddr payload_device_addr = memory->GpuToCpuAddress(gpu_addr).value_or(0);
    if (payload_device_addr != 0) {
        InvalidatePendingOcclusion(payload_device_addr, has_timeout ? 16u : 4u);
    }
    const bool is_fence = True(flags & VideoCommon::QueryPropertiesFlags::IsAFence);
    const bool behind_readback =
        Settings::IsGpuReadbackExact() || !CommitReadbacksForEarlySignal();
    // Semaphores only move forward: a later payload may not overtake a held one.
    const bool chained = m_payloads_held.load(std::memory_order_acquire) != 0;
    if (behind_readback || chained) {
        m_payloads_held.fetch_add(1, std::memory_order_relaxed);
        std::function<void()> held = [this, publish] {
            publish();
            m_payloads_held.fetch_sub(1, std::memory_order_release);
        };
        if (!m_fence_manager.AttachToLastFence(std::move(held))) {
            SignalFence(std::move(held));
        }
        return;
    }
    if (payload_device_addr != 0) {
        DiscardReadbacksForEarlySignal(payload_device_addr, has_timeout ? 16u : 4u);
    }
    publish();
    if (is_fence) {
        SignalReference();
    }
}

void RasterizerMetal::BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr,
                                                uint32_t size) {
    // Only updates GPU-thread-private channel_state->uniform_buffers (matches RasterizerVulkan).
    m_buffer_cache.BindGraphicsUniformBuffer(stage, index, gpu_addr, size);
}

void RasterizerMetal::DisableGraphicsUniformBuffer(size_t stage, uint32_t index) {
    m_buffer_cache.DisableGraphicsUniformBuffer(stage, index);
}

bool RasterizerMetal::PrefetchUniform(size_t stage, uint32_t index, DAddr device_addr, uint32_t max_size,
                                      VideoCommon::UniformPrefetch& prefetch) {
    return m_buffer_cache.PrefetchUniform(stage, index, device_addr, max_size, prefetch);
}

uint64_t RasterizerMetal::UniformPrefetchPosition() {
    return m_buffer_cache.UniformPrefetchPosition();
}

void RasterizerMetal::ApplyUniformPrefetch(size_t stage, uint32_t index,
                                           const VideoCommon::UniformPrefetch& prefetch) {
    m_buffer_cache.ApplyUniformPrefetch(stage, index, prefetch);
}

void RasterizerMetal::ResetUniformPrefetch(uint64_t position) {
    m_buffer_cache.ResetUniformPrefetch(position);
}

void RasterizerMetal::FlushAll() {}

void RasterizerMetal::FlushRegion(DAddr addr, uint64_t size, CacheType which) {
    FlushRegionImpl(addr, size, which, false);
}

void RasterizerMetal::FlushNativeRegion(DAddr addr, uint64_t size) {
    FlushRegionImpl(addr, size, CacheType::All, true);
}

void RasterizerMetal::FlushRegionImpl(DAddr addr, uint64_t size, CacheType which, bool native_read) {
    if (addr == 0 || size == 0) {
        return;
    }
    // Pages no cache registered are skipped without taking any lock.
    which = m_device_memory.FilterFlushCaches(addr, size, which);
    if (True(which & CacheType::TextureCache)) {
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.DownloadMemory(addr, size, native_read);
    }
    if (True(which & CacheType::BufferCache)) {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.DownloadMemory(addr, size);
    }
    // An engine reading a pending occlusion result from guest memory, in GPU order: Vulkan's
    // query cache flushes it the same way.
    if (True(which & CacheType::QueryCache)) {
        if (const uint64_t tick = PendingOcclusionTickAt(addr, size); tick != 0) {
            m_scheduler.Wait(tick);
            ResolveOcclusionQueries(false);
        }
    }
}

bool RasterizerMetal::MayFlushSharedPage(DAddr addr, uint64_t size) {
    return m_buffer_cache.MayHaveGpuWrites(addr, size) ||
           m_texture_cache.MayHaveUnpublishedReadImage(addr, size);
}

bool RasterizerMetal::MayHaveComputeWrites(DAddr addr, uint64_t size) {
    return m_coherence_manager.MayHaveComputeWrites(addr, size);
}

uint64_t RasterizerMetal::ComputeWriteEpoch() {
    return m_coherence_manager.ComputeWriteEpoch();
}

bool RasterizerMetal::AwaitsProtectedDownload(DAddr addr, uint64_t size) {
    return ((!Settings::IsReadbackWaitSkipped() || m_buffer_cache.HasReadCachedProtectedDownloads()) &&
            m_buffer_cache.AwaitsProtectedDownload(addr, size)) ||
           m_coherence_manager.AnyQueryProtectedResultPages(addr, size);
}

bool RasterizerMetal::AwaitsProtectedBufferDownload(DAddr addr, uint64_t size) {
    return m_coherence_manager.AwaitsProtectedBufferOrImageDownload(addr, size);
}

bool RasterizerMetal::HasReadCachedProtectedDownloads() const {
    return m_buffer_cache.HasReadCachedProtectedDownloads() ||
           m_texture_cache.HasReadCachedProtectedDownloads();
}

void RasterizerMetal::WaitProtectedBufferDownloads(DAddr addr, uint64_t size) {
    m_buffer_cache.WaitProtectedDownload(addr, size);
    m_texture_cache.WaitProtectedDownload(addr, size);
}

uint64_t RasterizerMetal::PendingOcclusionTickAt(DAddr addr, uint64_t size) {
    if (m_pending_occlusion_count.load(std::memory_order_acquire) == 0) {
        return 0;
    }
    if (m_device_memory.ProtectsQueryResults() &&
        !m_coherence_manager.AnyQueryProtectedResultPages(addr, size)) {
        return 0;
    }
    uint64_t tick = 0;
    std::scoped_lock lock{m_occlusion_mutex};
    for (const PendingOcclusion& query : m_pending_occlusion) {
        if (query.invalidated) {
            continue;
        }
        const uint64_t query_size = query.has_timeout ? 16 : 4;
        if (query.device_addr != 0 && query.device_addr < addr + size &&
            addr < query.device_addr + query_size) {
            tick = std::max(tick, query.tick);
        }
    }
    return tick;
}

bool RasterizerMetal::HasPendingResult(DAddr addr, uint64_t size) {
    if (!m_coherence_manager.AnyQueryProtectedResultPages(addr, size)) {
        return false;
    }
    const uint64_t tick = PendingOcclusionTickAt(addr, size);
    if (tick == 0) {
        return false;
    }
    // Only wait inline when the query's tick is already submitted (never flush from a CPU
    // thread mid-render-pass, which could split a counting pass and overwrite visibility slots).
    // When unsubmitted, return true so AwaitPendingResult kicks SignalReference() at a clean
    // GPU command boundary; the subsequent poll then waits directly on Metal's semaphore.
    constexpr std::chrono::milliseconds MAX_INLINE_WAIT{100};
    if (!m_scheduler.TryWaitSubmitted(tick, MAX_INLINE_WAIT)) {
        return true;
    }
    ResolveOcclusionQueries(false);
    return PendingOcclusionTickAt(addr, size) != 0;
}

void RasterizerMetal::ProtectResult(DAddr addr, uint64_t size, int32_t delta) {
    // As Vulkan's query cache: the guest may poll a result without waiting on a semaphore,
    // and native code reads guest memory directly. Read before the answer lands, Tears of
    // the Kingdom saw the previous value and culled grass for a frame. A CPU access to a
    // neighbouring guest page of the same host page must not open it early either.
    // For delta > 0, set protected result page bit BEFORE applying PROT_NONE so a faulting
    // guest CPU never observes PROT_NONE while HasPendingResult/PendingOcclusionTickAt is false.
    // For delta < 0, clear protected result page bit before releasing PROT_NONE.
    // Only update host page protections on 0 <-> 1 count transitions per 4 KiB page.
    boost::container::small_vector<uint64_t, 4> transitioned_pages;
    {
        std::scoped_lock lock{m_protected_result_mutex};
        const uint64_t end = Common::AlignUp(addr + size, Core::DEVICE_PAGESIZE);
        for (uint64_t page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
             page += Core::DEVICE_PAGESIZE) {
            if (delta > 0) {
                if (m_protected_result_counts[page]++ == 0) {
                    m_coherence_manager.SetQueryProtectedResultPage(page);
                    transitioned_pages.push_back(page);
                }
                continue;
            }
            const std::unordered_map<uint64_t, uint32_t>::iterator it = m_protected_result_counts.find(page);
            if (it != m_protected_result_counts.end() && --it->second == 0) {
                m_protected_result_counts.erase(it);
                m_coherence_manager.ClearQueryProtectedResultPage(page);
                transitioned_pages.push_back(page);
            }
        }
    }
    const int32_t page_delta = delta > 0 ? 1 : -1;
    for (const uint64_t page : transitioned_pages) {
        m_device_memory.UpdatePagesReadCachedCount(page, Core::DEVICE_PAGESIZE, page_delta);
    }
}

bool RasterizerMetal::CommitReadbacksForEarlySignal() {
    // Without CPU faults on pending readbacks, fast readback accepts stale reads.
    if (!m_device_memory.ProtectsReadCachedPages()) {
        return true;
    }
    bool pending;
    {
        Common::ScopedLockBoth lock{m_buffer_cache.mutex, m_texture_cache.mutex};
        pending = m_buffer_cache.HasUncommittedFlushes() || m_texture_cache.HasUncommittedFlushes();
    }
    if (pending) {
        m_fence_manager.SignalReference();
    }
    Common::ScopedLockBoth lock{m_buffer_cache.mutex, m_texture_cache.mutex};
    return !m_texture_cache.HasUnprotectedDownloads() && !m_buffer_cache.HasUnprotectedDownloads();
}

void RasterizerMetal::DiscardReadbacksForEarlySignal(DAddr addr, uint64_t size) {
    std::scoped_lock lock{m_buffer_cache.mutex};
    if (m_buffer_cache.IsRegionGpuModified(addr, size)) {
        m_buffer_cache.EngineWriteMemory(addr, size);
    }
}

VideoCore::SharedPageAccess RasterizerMetal::ObserveSharedPage(DAddr addr, uint64_t size) {
    bool deferred = false;
    {
        std::scoped_lock lock{m_buffer_cache.mutex};
        if (m_buffer_cache.IsRegionGpuModified(addr, size)) {
            if (!m_buffer_cache.IsGpuModifiedRegionProtected(addr, size)) {
                return VideoCore::SharedPageAccess::Flush;
            }
            if (!Settings::IsReadbackWaitSkipped() ||
                m_buffer_cache.HasReadCachedProtectedDownloads()) {
                deferred = true;
            }
        }
    }
    std::scoped_lock lock{m_texture_cache.mutex};
    if (m_texture_cache.ObserveReadImages(addr, size)) {
        return VideoCore::SharedPageAccess::Flush;
    }
    return deferred ? VideoCore::SharedPageAccess::Deferred : VideoCore::SharedPageAccess::Current;
}

bool RasterizerMetal::MustFlushRegion(DAddr addr, uint64_t size, CacheType which) {
    which = m_device_memory.FilterFlushCaches(addr, size, which);
    // Pending occlusion results must be flushed at any accuracy, as on Vulkan.
    if (True(which & CacheType::QueryCache) && PendingOcclusionTickAt(addr, size) != 0) {
        return true;
    }
    if (True(which & CacheType::BufferCache) && m_buffer_cache.MayHaveGpuWrites(addr, size)) {
        std::scoped_lock lock{m_buffer_cache.mutex};
        if (m_buffer_cache.IsRegionGpuModified(addr, size)) {
            return true;
        }
    }
    // Below High accuracy the texture cache is not consulted at all, matching
    // Vulkan. Answering yes makes the engine read a render target back through
    // guest memory, a full drain plus a download.
    if (!videoSettings.check_modified_textures) {
        return false;
    }
    if (True(which & CacheType::TextureCache)) {
        std::scoped_lock lock{m_texture_cache.mutex};
        return m_texture_cache.IsRegionGpuModified(addr, size);
    }
    return false;
}

RasterizerDownloadArea RasterizerMetal::GetFlushArea(DAddr addr, uint64_t size) {
    if (True(m_device_memory.FilterFlushCaches(addr, size, CacheType::TextureCache))) {
        std::scoped_lock lock{m_texture_cache.mutex};
        std::optional<RasterizerDownloadArea> area = m_texture_cache.GetFlushArea(addr, size);
        if (area) {
            return *area;
        }
    }
    {
        std::scoped_lock lock{m_buffer_cache.mutex};
        std::optional<RasterizerDownloadArea> area = m_buffer_cache.GetFlushArea(addr, size);
        if (area) {
            return *area;
        }
    }
    return RasterizerDownloadArea{
        .startAddress = Common::AlignDown(addr, Core::DEVICE_PAGESIZE),
        .endAddress = Common::AlignUp(addr + size, Core::DEVICE_PAGESIZE),
        .preemtive = true,
    };
}

void RasterizerMetal::InvalidateRegion(DAddr addr, uint64_t size, CacheType which) {
    if (addr == 0 || size == 0) {
        return;
    }
    InvalidatePendingOcclusion(addr, size);
    if (True(which & CacheType::TextureCache)) {
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.WriteMemory(addr, size,
                                    VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw);
    }
    if (True(which & CacheType::BufferCache)) {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.WriteMemory(addr, size);
    }
    if (True(which & CacheType::ShaderCache)) {
        m_pipeline_cache.InvalidateRegion(addr, size);
    }
}

void RasterizerMetal::InnerInvalidation(
    std::span<const std::pair<DAddr, std::size_t>> sequences) {
    InvalidateSequences(sequences, false);
    // Copy and inline engines wrote these bytes, maybe where no host buffer holds them
    m_buffer_cache.NoteEngineWrite();
}

void RasterizerMetal::InnerConstBufferInvalidation(
    std::span<const std::pair<DAddr, std::size_t>> sequences) {
    // Maxwell3D journals constant buffer uploads for the bindings that read them
    InvalidateSequences(sequences, true);
}

void RasterizerMetal::InvalidateSequences(
    std::span<const std::pair<DAddr, std::size_t>> sequences, bool const_buffer_uploads) {
    // Overridden purely for the LOCKING: the base class takes a pair of
    // cache-mutex round-trips per page rather than per batch.
    if (m_pending_occlusion_count.load(std::memory_order_acquire) != 0) {
        for (const auto& [addr, size] : sequences) {
            InvalidatePendingOcclusion(addr, size);
        }
    }
    {
        std::scoped_lock lock{m_texture_cache.mutex};
        const bool keep_tracked = VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw;
        for (const auto& [addr, size] : sequences) {
            if (addr == 0 || size == 0) {
                continue;
            }
            m_texture_cache.WriteMemory(addr, size, keep_tracked);
        }
    }
    {
        std::scoped_lock lock{m_buffer_cache.mutex};
        for (const auto& [addr, size] : sequences) {
            if (addr == 0 || size == 0) {
                continue;
            }
            m_buffer_cache.WriteMemoryProvenFull(
                addr, size,
                const_buffer_uploads ? VideoCommon::Coherence::CommandClass::CpuWrite
                                     : VideoCommon::Coherence::CommandClass::InlineUpload,
                const_buffer_uploads ? VideoCommon::Coherence::AccessStage::Host
                                     : VideoCommon::Coherence::AccessStage::Transfer);
        }
    }
    for (const auto& [addr, size] : sequences) {
        if (addr == 0 || size == 0) {
            continue;
        }
        m_pipeline_cache.InvalidateRegion(addr, size);
    }
}

void RasterizerMetal::OnCacheInvalidation(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return;
    }
    {
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.WriteMemory(addr, size);
    }
    {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.WriteMemory(addr, size);
    }
    m_pipeline_cache.InvalidateRegion(addr, size);
}

uint64_t RasterizerMetal::OnCacheInvalidationAhead(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return 0;
    }
    std::scoped_lock lock{m_buffer_cache.mutex};
    return m_buffer_cache.WriteMemoryAhead(addr, size);
}

bool RasterizerMetal::IsReadCachedOnlyForQueryResults(DAddr addr, uint64_t size) const {
    const DAddr end = addr + size;
    for (DAddr page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
         page += Core::DEVICE_PAGESIZE) {
        if (!m_coherence_manager.AnyQueryProtectedResultPages(page, Core::DEVICE_PAGESIZE) ||
            !m_device_memory.IsReadCachedOnce(page, Core::DEVICE_PAGESIZE)) {
            return false;
        }
    }
    return true;
}

void RasterizerMetal::OnCoarseCacheInvalidation(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return;
    }
    const VideoCommon::CacheType caches = m_device_memory.FilterFlushCaches(
        addr, size, CacheType::BufferCache | CacheType::TextureCache);
    if (True(caches & CacheType::TextureCache)) {
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.WriteMemory(addr, size);
    }
    if (True(caches & CacheType::BufferCache)) {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.CoarseWriteMemory(addr, size);
    }
    m_pipeline_cache.InvalidateRegion(addr, size);
}

bool RasterizerMetal::OnCPUWrite(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return false;
    }
    InvalidatePendingOcclusion(addr, size);
    m_pipeline_cache.OnCacheInvalidation(addr, size);
    const VideoCommon::CacheType caches = m_device_memory.FilterFlushCaches(
        addr, size, CacheType::BufferCache | CacheType::TextureCache);
    if (True(caches & CacheType::BufferCache)) {
        std::scoped_lock lock{m_buffer_cache.mutex};
        if (m_buffer_cache.OnCPUWrite(addr, size)) {
            return true;
        }
    }
    if (True(caches & CacheType::TextureCache)) {
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.WriteMemory(addr, size);
    }
    if (caches != CacheType::None) {
        m_coherence_manager.RecordDeviceWrite(m_device_memory, addr, size,
                                              [&] { return m_scheduler.CurrentTick(); });
    }
    return false;
}

void RasterizerMetal::OnGuestSynchronization() {
    // Writes to pages already CPU-modified go unreported
    m_buffer_cache.OnGuestSynchronization();
    m_texture_cache.OnGuestSynchronization();
}

void RasterizerMetal::InvalidateGPUCache() {
    m_gpu.InvalidateGPUCache();
}

void RasterizerMetal::UnmapMemory(DAddr addr, uint64_t size) {
    InvalidatePendingOcclusion(addr, size);
    {
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.UnmapMemory(addr, size);
    }
    {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.InvalidateMemory(addr, size);
    }
    m_pipeline_cache.OnCacheInvalidation(addr, size);
}

void RasterizerMetal::ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size,
                                      bool preserve_contents) {
    std::scoped_lock lock{m_texture_cache.mutex};
    m_texture_cache.UnmapGPUMemory(as_id, addr, size, preserve_contents);
}

// These four must go through FenceManager rather than flushing inline. Flushing
// on every guest fence signal removes all CPU/GPU overlap and slows the guest by
// roughly two orders of magnitude.
void RasterizerMetal::SignalFence(std::function<void()>&& func) {
    DrainPendingXfb(XfbDrain::ForGuestRead);
    // As on Vulkan: the guest signal waits for the host fence, the guest takes it as
    // the GPU being done with everything before it.
    m_fence_manager.SignalQueryFence(std::move(func));
}

void RasterizerMetal::SignalMemoryOperationFence(std::function<void()>&& func) {
    DrainPendingXfb(XfbDrain::ForGuestRead);
    m_fence_manager.SignalMemoryOperationFence(std::move(func));
}

void RasterizerMetal::WaitForFence() {
    DrainPendingXfb(XfbDrain::ForGuestRead);
    m_fence_manager.WaitForFence();
}

void RasterizerMetal::SyncOperation(std::function<void()>&& func) {
    DrainPendingXfb(XfbDrain::ForGuestRead);
    m_fence_manager.SyncOperation(std::move(func));
}

void RasterizerMetal::SignalSyncPoint(uint32_t value) {
    DrainPendingXfb(XfbDrain::ForGuestRead);
    m_fence_manager.SignalSyncPoint(value);
}

void RasterizerMetal::SignalSyncPointPassedAtDecode(uint32_t value) {
    DrainPendingXfb(XfbDrain::ForGuestRead);
    m_fence_manager.SignalSyncPointPassedAtDecode(value);
}

void RasterizerMetal::SignalReference() {
    if (m_pending_occlusion_count.load(std::memory_order_acquire) != 0) {
        // Retire any occlusion results whose submission already completed so a guest CPU
        // waiting in AwaitPendingResult unblocks immediately without queueing a new fence.
        ResolveOcclusionQueries(false);
        if (m_pending_occlusion_count.load(std::memory_order_acquire) != 0) {
            m_occlusion_needs_fence.store(true, std::memory_order_release);
            m_fence_manager.SyncOperation([this] { ResolveOcclusionQueries(false); });
        }
    }
    m_fence_manager.SignalReference();
}

void RasterizerMetal::ReleaseFences(bool force) {
    m_fence_manager.WaitPendingFences(force);
}

void RasterizerMetal::WaitForIdle() {
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        m_coherence_manager.Dependencies().RecordBarrier(m_scheduler.CurrentTick());
    }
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

RasterizerMetal::FrameDraws RasterizerMetal::TakeFrameDraws() {
    bool new_render_targets{};
    {
        std::scoped_lock lock{m_texture_cache.mutex};
        new_render_targets = m_texture_cache.TakeNewRenderTargets();
    }
    return {std::exchange(m_frame_draws, 0), std::exchange(m_frame_skipped_draws, 0),
            new_render_targets};
}

void RasterizerMetal::TickFrame() {
    VideoCommon::IR::OnFrame();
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
    ResolveOcclusionQueries(false);
    if (m_lifetime_manager.GetStats().pending_objects != 0) {
        m_lifetime_manager.RefreshTimelines();
    }
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        VideoCommon::Coherence::PhysicalDependencyTracker& deps =
            m_coherence_manager.Dependencies();
        VideoCommon::TimelinePoint completed{};
        completed.ticks[static_cast<std::size_t>(VideoCommon::QueueId::Graphics)] =
            m_scheduler.GetMasterSemaphore().KnownGpuTick();
        if (deps.PruneOnCompleteEnabled()) {
            (void)deps.PruneCompleted(completed);
        } else {
            deps.CollectRetiredResources(completed);
        }
        deps.RecordFrameSample();
    }
    m_fence_manager.TickFrame();
    // Required, or the bucketed staging cache holds its high-water mark for the
    // rest of the session - every converted index buffer takes one.
    m_staging_pool.TickFrame();
    {
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.TickFrame();
    }
    {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.TickFrame();
    }
    m_pipeline_cache.EndFrame();
}

bool RasterizerMetal::HasDrawTransformFeedback() {
    // Gated on this backend's XFB emulation, not a device feature: with it off
    // nothing fills the capture buffer, so macro.cpp's CPU fallback is better.
    return Metal::Options::TransformFeedback();
}


bool RasterizerMetal::ResolveBufferPredicate(MTL::Buffer*& out_buffer, uint32_t& out_offset) {
    std::scoped_lock lock{m_buffer_cache.mutex};
    const auto [buffer, offset] = m_buffer_cache.ObtainCPUBuffer(
        m_gpu_predicate.predicate_cpu_addr, m_gpu_predicate.predicate_bytes,
        VideoCommon::ObtainBufferSynchronize::FullSynchronize,
        VideoCommon::ObtainBufferOperation::DoNothing);
    if (buffer == nullptr || buffer->Handle() == nullptr || (offset & 3u) != 0u) {
        return false;
    }
    out_buffer = buffer->Handle();
    out_offset = offset;
    if (m_scheduler.IsBufferWritten(out_buffer)) {
        m_scheduler.Flush();
    }
    return true;
}

bool RasterizerMetal::EvaluateGpuPredicateOnCpu() {
    if (!m_gpu_predicate.active || m_gpu_predicate.engine != maxwell3d) {
        return true;
    }
    if (m_gpu_predicate.cpu_resolved) {
        return m_gpu_predicate.cpu_result;
    }
    if (!m_gpu_predicate.from_buffer) {
        ResolveOcclusionQueriesAt(m_gpu_predicate.condition_addr, 24);
    }
    bool result = true;
    if (gpu_memory != nullptr) {
        Tegra::Engines::Maxwell3D::Regs::ReportSemaphore::Compare cmp{};
        if (m_gpu_predicate.from_buffer) {
            gpu_memory->ReadBlock(m_gpu_predicate.condition_addr, &cmp, sizeof(cmp));
        } else {
            gpu_memory->ReadBlockUnsafe(m_gpu_predicate.condition_addr, &cmp, sizeof(cmp));
        }
        using Mode = VideoCommon::IR::Predicate::Mode;
        switch (m_gpu_predicate.mode) {
        case Mode::Conditional:
            result = cmp.initial_sequence != 0u && cmp.initial_mode != 0u;
            break;
        case Mode::IfEqual:
            result = cmp.initial_sequence == cmp.current_sequence &&
                     cmp.initial_mode == cmp.current_mode;
            break;
        case Mode::IfNotEqual:
            result = cmp.initial_sequence != cmp.current_sequence ||
                     cmp.initial_mode != cmp.current_mode;
            break;
        default:
            result = true;
            break;
        }
    }
    m_gpu_predicate.cpu_resolved = true;
    m_gpu_predicate.cpu_result = result;
    return result;
}

bool RasterizerMetal::AccelerateConditionalRendering() {
    m_gpu_predicate = {};
    if (!maxwell3d || !gpu_memory) {
        return false;
    }
    const VideoCommon::IR::Predicate predicate = maxwell3d->CurrentPredicate();
    if (predicate.mode == VideoCommon::IR::Predicate::Mode::Disabled) {
        return false;
    }
    const GPUVAddr addr = predicate.address;
    const bool uses_b = predicate.mode != VideoCommon::IR::Predicate::Mode::Conditional;
    if (m_coherence_manager.DependenciesEnabled() && addr != 0) [[unlikely]] {
        VideoCommon::Coherence::PhysicalDependencyTracker& deps =
            m_coherence_manager.Dependencies();
        const uint64_t bytes = uses_b ? 24 : 8;
        VideoCommon::Coherence::ScopedDependencyCommand dep_cmd(
            &deps, VideoCommon::Coherence::CommandDescriptor{
                       .kind = VideoCommon::Coherence::CommandClass::Query,
                       .tick = m_scheduler.CurrentTick(),
                       .mapping_gen = m_coherence_manager.MappingGeneration(),
                       .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                   });
        deps.AddGuestAccess(*gpu_memory, m_device_memory, addr, bytes,
                            VideoCommon::Coherence::AccessIntent::Read,
                            VideoCommon::Coherence::AccessStage::Query,
                            VideoCommon::Coherence::ResourceRef{
                                .domain = VideoCommon::Coherence::ResourceDomain::Query,
                            });
    }

    // Retire any occlusion queries whose GPU tick already finished (non-blocking).
    ResolveOcclusionQueries(false);

    bool has_q0 = false;
    bool has_q1 = false;
    bool misaligned = false;
    PendingOcclusion q0{};
    PendingOcclusion q1{};
    {
        std::scoped_lock lock{m_occlusion_mutex};
        for (const PendingOcclusion& query : m_pending_occlusion) {
            if (query.invalidated) {
                continue;
            }
            const uint64_t query_size = query.has_timeout ? 16u : 4u;
            if (query.gpu_addr < addr + 8u && addr < query.gpu_addr + query_size) {
                if (query.gpu_addr == addr) {
                    q0 = query;
                    has_q0 = true;
                } else {
                    misaligned = true;
                }
            }
            if (uses_b && query.gpu_addr < addr + 24u && addr + 16u < query.gpu_addr + query_size) {
                if (query.gpu_addr == addr + 16u) {
                    q1 = query;
                    has_q1 = true;
                } else {
                    misaligned = true;
                }
            }
        }
    }

    if (!has_q0 && !has_q1) {
        // If the predicate address lives in a GPU-modified BufferCache buffer (e.g.
        // compute/SSBO culling in Luigi's Mansion 3), evaluate it directly on the GPU
        // instead of falling back to ReadBlock() -> DownloadMemory() -> Scheduler::Wait().
        if (m_buffer_cache_runtime.GetIndexPass().HasConditionalDraw()) {
            const uint32_t pred_bytes = uses_b ? 24u : 8u;
            if (const std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(addr)) {
                std::scoped_lock lock{m_buffer_cache.mutex};
                if (m_buffer_cache.IsRegionGpuModified(*cpu_addr, pred_bytes)) {
                    const auto [buffer, offset] = m_buffer_cache.ObtainCPUBuffer(
                        *cpu_addr, pred_bytes, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                        VideoCommon::ObtainBufferOperation::DoNothing);
                    if (buffer != nullptr && buffer->Handle() != nullptr && (offset & 3u) == 0u) {
                        m_gpu_predicate = GpuPredicate{
                            .active = true,
                            .cpu_resolved = false,
                            .cpu_result = true,
                            .engine = maxwell3d,
                            .mode = predicate.mode,
                            .condition_addr = addr,
                            .from_buffer = true,
                            .predicate_cpu_addr = *cpu_addr,
                            .predicate_bytes = pred_bytes,
                            .wait_tick = 0u,
                        };
                        return true;
                    }
                }
            }
        }
        // Results are already in guest RAM: let Maxwell3D::ProcessQueryCondition
        // evaluate them directly on CPU with zero GPU work and zero stall.
        return false;
    }

    const bool slots_fit = (!has_q0 || (q0.end_slot >= q0.first_slot &&
                                        q0.end_slot - q0.first_slot <= VISIBILITY_SLOTS)) &&
                           (!has_q1 || (q1.end_slot >= q1.first_slot &&
                                        q1.end_slot - q1.first_slot <= VISIBILITY_SLOTS));
    if (misaligned || !slots_fit || !m_visibility_buffer ||
        !m_buffer_cache_runtime.GetIndexPass().HasConditionalDraw()) {
        ResolveOcclusionQueriesAt(addr, 24);
        return false;
    }

    // Use ReadBlockUnsafe so reading a retired operand on the same 4 KiB page as an
    // in-flight query does not trigger a synchronous QueryCache page flush.
    uint64_t val_a = 0;
    uint64_t val_b = 0;
    if (!has_q0 || !q0.has_timeout) {
        gpu_memory->ReadBlockUnsafe(addr, &val_a, sizeof(val_a));
    }
    if (uses_b && (!has_q1 || !q1.has_timeout)) {
        gpu_memory->ReadBlockUnsafe(addr + 16u, &val_b, sizeof(val_b));
    }

    m_gpu_predicate = GpuPredicate{
        .active = true,
        .cpu_resolved = false,
        .cpu_result = true,
        .engine = maxwell3d,
        .mode = predicate.mode,
        .condition_addr = addr,
        .a_from_gpu = has_q0,
        .a_is_64bit = has_q0 ? q0.has_timeout : true,
        .a_first_slot = has_q0 ? q0.first_slot : 0u,
        .a_end_slot = has_q0 ? q0.end_slot : 0u,
        .a_cpu_value = val_a,
        .b_from_gpu = has_q1,
        .b_is_64bit = has_q1 ? q1.has_timeout : true,
        .b_first_slot = has_q1 ? q1.first_slot : 0u,
        .b_end_slot = has_q1 ? q1.end_slot : 0u,
        .b_cpu_value = val_b,
        .wait_tick = std::max(has_q0 ? q0.tick : 0u, has_q1 ? q1.tick : 0u),
    };
    return true;
}

bool RasterizerMetal::AccelerateSurfaceCopy(const VideoCommon::IR::BlitSurface& src,
                                            const VideoCommon::IR::BlitSurface& dst,
                                            const VideoCommon::IR::BlitConfig& copy_config) {
    std::scoped_lock lock{m_texture_cache.mutex};
    return m_texture_cache.BlitImage(dst, src, copy_config);
}

VideoCore::AccelerateDMAInterface& RasterizerMetal::AccessAccelerateDMA() {
    return m_accelerate_dma;
}

void RasterizerMetal::AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                               std::span<const uint8_t> memory) {
    VideoCommon::Coherence::ScopedDependencyCommand dep_cmd;
    if (m_coherence_manager.DependenciesEnabled() && gpu_memory) [[unlikely]] {
        VideoCommon::Coherence::PhysicalDependencyTracker& deps =
            m_coherence_manager.Dependencies();
        dep_cmd.Begin(&deps, VideoCommon::Coherence::CommandDescriptor{
                                 .kind = VideoCommon::Coherence::CommandClass::InlineUpload,
                                 .tick = m_scheduler.CurrentTick(),
                                 .mapping_gen = m_coherence_manager.MappingGeneration(),
                                 .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                             });
        deps.AddGuestAccess(*gpu_memory, m_device_memory, address, copy_size,
                            VideoCommon::Coherence::AccessIntent::Write,
                            VideoCommon::Coherence::AccessStage::Transfer);
    }
    // The write is the point of this call - invalidating alone leaves the caches
    // re-reading memory nothing ever wrote. Kepler uploads the compute launch
    // descriptor this way, so dropping it zeroes program_start.
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(address);
    if (!cpu_addr) {
        gpu_memory->WriteBlock(address, memory.data(), copy_size);
        m_gpu.InvalidateGPUCache();
        return;
    }
    gpu_memory->WriteBlockUnsafe(address, memory.data(), copy_size);
    InvalidateRegion(*cpu_addr, copy_size);

    std::scoped_lock lock{m_buffer_cache.mutex};
    // The handles of a constant buffer no host buffer holds are read from guest memory
    m_buffer_cache.NoteEngineWrite();
    if (!m_buffer_cache.InlineMemory(*cpu_addr, copy_size, memory)) {
        InvalidateRegion(*cpu_addr, copy_size);
    }
}

void RasterizerMetal::LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                                        const VideoCore::DiskResourceLoadCallback& callback,
                                        std::string_view content_identity, std::string_view game_path,
                                        std::string_view game_context,
                                        VideoCore::ShaderImportRequest* import) {
    m_pipeline_cache.LoadDiskResources(title_id, stop_loading, callback, content_identity, game_path,
                                       game_context, import);
    if (m_pipeline_cache.NeedsGuestRegisters()) {
        std::scoped_lock lk{config_mutex};
        for (const size_t storage_id : active_channel_ids) {
            Tegra::Engines::Maxwell3D& m3d = channel_storage[storage_id].maxwell3d;
            m3d.dirty.SetKeepGpuRegs(true);
            m3d.SyncIrOnlyRegs();
        }
    }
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

void RasterizerMetal::InitializeChannel(Tegra::Control::ChannelState& channel) {
    // Transform feedback that stops and starts again between two draws begins a new session:
    // only the register shows it. The blocks tell every other change.
    Maxwell3D::DirtyState& dirty = channel.maxwell_3d->dirty;
    dirty.tables[0][MAXWELL3D_REG_INDEX(transform_feedback_enabled)] = Dirty::XfbSession;
    dirty.keep_gpu_regs.store(m_pipeline_cache.NeedsGuestRegisters(), std::memory_order_relaxed);
    VideoCommon::Dirty::TakeChangesFromBlocks(dirty);

    CreateChannel(channel);
    {
        Common::ScopedLockBoth lock{m_texture_cache.mutex, m_buffer_cache.mutex};
        m_texture_cache.CreateChannel(channel);
        m_buffer_cache.CreateChannel(channel);
    }
    m_pipeline_cache.CreateChannel(channel);
}

void RasterizerMetal::BindChannel(Tegra::Control::ChannelState& channel) {
    m_gpu_predicate = {};
    BindToChannel(channel.bind_id);
    {
        Common::ScopedLockBoth lock{m_texture_cache.mutex, m_buffer_cache.mutex};
        m_texture_cache.BindToChannel(channel.bind_id);
        m_buffer_cache.BindToChannel(channel.bind_id);
    }
    m_pipeline_cache.BindToChannel(channel.bind_id);
    SetDrawBlocks(&channel.maxwell_3d->draw_manager->IrFrontend().Blocks());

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

void RasterizerMetal::ReleaseChannel(int32_t channel_id) {
    m_gpu_predicate = {};
    // Drain pending occlusion queries before erasing the channel so no in-flight
    // query retains a dangling Tegra::MemoryManager* after teardown.
    ResolveOcclusionQueries(true);
    EraseChannel(channel_id);
    if (current_channel_id == UNSET_CHANNEL) {
        // The blocks belong to the channel
        SetDrawBlocks(nullptr);
    }
    {
        Common::ScopedLockBoth lock{m_texture_cache.mutex, m_buffer_cache.mutex};
        m_texture_cache.EraseChannel(channel_id);
        m_buffer_cache.EraseChannel(channel_id);
    }
    m_pipeline_cache.EraseChannel(channel_id);
}

} // namespace Metal
