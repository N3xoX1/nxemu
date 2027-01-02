// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Resources the shaders of a draw read: the argument buffer of each stage

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/cityhash.h"
#include "module_common/log.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_rasterizer.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/renderer_metal/mtl_shader_bindings.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"
#include "yuzu_video_core/textures/texture.h"

namespace Metal {

namespace {

[[nodiscard]] bool UsesDimensionsStorage(const Shader::TextureDescriptor& desc,
                                         bool vertex_stage) noexcept {
    return vertex_stage && desc.dimensions_only && !desc.is_bindless && !desc.is_depth &&
           !desc.is_multisample && desc.type == Shader::TextureType::Color2D;
}

} // Anonymous namespace

void RasterizerMetal::BindTexelBuffers(
    std::optional<size_t> stage, std::span<const Shader::TextureBufferDescriptor> texture_buffers,
    std::span<const Shader::ImageBufferDescriptor> image_buffers,
    std::span<const VideoCommon::ImageViewInOut> views, size_t& view_it) {
    size_t index = 0;
    const auto bind = [&](uint32_t count, bool is_image, bool is_written,
                          Shader::ImageFormat declared) {
        for (uint32_t element = 0; element < count; ++element) {
            const VideoCommon::ImageViewId id = views[view_it++].id;
            if (id) {
                ImageView& view = m_texture_cache.GetImageView(id);
                const VideoCore::Surface::PixelFormat format =
                    TexelBufferFormat(view.format, is_image, declared);
                if (stage) {
                    m_buffer_cache.BindGraphicsTextureBuffer(
                        *stage, index, view.gpu_addr, view.BufferSize(), format, is_written);
                } else {
                    m_buffer_cache.BindComputeTextureBuffer(index, view.gpu_addr, view.BufferSize(),
                                                            format, is_written);
                }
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
    for (const Shader::TextureBufferDescriptor& desc : texture_buffers) {
        bind(desc.count, false, false, Shader::ImageFormat::Typeless);
    }
    for (const Shader::ImageBufferDescriptor& desc : image_buffers) {
        bind(desc.count, true, desc.is_written, desc.format);
    }
}

uint64_t RasterizerMetal::BuildStorageBufferSizes() {
    // MSL indexes by argument slot, including the uniform buffers preceding the SSBOs.
    // Reuse the argument arena and its per-submission cache for identical size tables.
    const std::span<const BufferBinding> buffers = m_buffer_cache_runtime.GetPendingBindings();
    m_argument_buffer.Reset();
    for (size_t i = 0; i < buffers.size(); i += 2) {
        const uint64_t high = i + 1 < buffers.size() ? buffers[i + 1].size : 0;
        m_argument_buffer.AddSlot(buffers[i].size | (high << 32));
    }
    const StagingBufferRef sizes = m_argument_buffer.Build();
    m_argument_buffer.Reset();
    return sizes.gpu_address;
}

void RasterizerMetal::AddTexelBufferArguments(
    std::span<const Shader::TextureBufferDescriptor> texture_buffers,
    std::span<const Shader::ImageBufferDescriptor> image_buffers, size_t& view_it) {
    const std::span<MTL::Texture* const> texel_views = m_buffer_cache_runtime.GetTexelViews();
    MTL::Texture* const null_texel = m_buffer_cache_runtime.GetNullTexelView();
    size_t texel_it = 0;
    const auto next_texel = [&]() -> MTL::Texture* {
        MTL::Texture* const view =
            texel_it < texel_views.size() ? texel_views[texel_it++] : nullptr;
        return view != nullptr ? view : null_texel;
    };
    for (const Shader::TextureBufferDescriptor& desc : texture_buffers) {
        for (uint32_t element = 0; element < desc.count; ++element) {
            ++view_it;
            // Read view, then the view with the guest's size.
            m_argument_buffer.AddImage(next_texel(), false);
            m_argument_buffer.AddImage(next_texel(), false);
        }
    }
    for (const Shader::ImageBufferDescriptor& desc : image_buffers) {
        for (uint32_t element = 0; element < desc.count; ++element) {
            ++view_it;
            m_argument_buffer.AddImage(next_texel(), desc.is_written);
            m_argument_buffer.AddImage(next_texel(), desc.is_written);
        }
    }
}

void RasterizerMetal::AddImageArguments(std::span<const Shader::ImageDescriptor> images,
                                        std::span<const VideoCommon::ImageViewInOut> views,
                                        size_t& view_it, const ImageView& null_view,
                                        RescalingMasks* rescaling, bool* reads_gpu_texture) {
    for (const Shader::ImageDescriptor& desc : images) {
        bool desc_rescaled = false;
        MTL::Texture* const null_img = null_view.Handle(desc.type);
        for (uint32_t element = 0; element < desc.count; ++element) {
            const VideoCommon::ImageViewId id = views[view_it++].id;
            MTL::Texture* image = nullptr;
            if (id) {
                ImageView& view = m_texture_cache.GetImageView(id);
                // Or a later sync from guest memory overwrites the result.
                if (desc.is_written && !desc.is_direct) {
                    m_texture_cache.MarkModification(view.image_id);
                }
                if (reads_gpu_texture != nullptr &&
                    m_texture_cache.IsImageGpuModified(view.image_id)) {
                    *reads_gpu_texture = true;
                }
                if (rescaling != nullptr) {
                    desc_rescaled |= m_texture_cache.IsRescaling(view);
                }
                image = view.StorageView(desc.type, desc.format);
            }
            m_argument_buffer.AddImage(image != nullptr ? image : null_img, desc.is_written);
        }
        if (rescaling != nullptr) {
            rescaling->PushImage(desc_rescaled);
        }
    }
}

uint32_t RasterizerMetal::SelectAttachmentReads(const CompactStageInfo& fragment,
                                           std::span<const VideoCommon::Bindings::AttachmentRead> reads,
                                           std::span<VideoCommon::ImageViewInOut> views,
                                           uint32_t scratch) {
    const Framebuffer* const framebuffer = m_texture_cache.GetFramebuffer();
    if (framebuffer == nullptr || framebuffer->Samples() != 1) {
        return Shader::Backend::SPIRV::NO_ATTACHMENT_READS;
    }
    const IR::ViewportsBlock& viewports = *ir_draw->viewports;
    // The viewport maps the screen position varying to the texel of the pixel being shaded:
    // it covers the whole texture, flipped like a Vulkan viewport with a negative height.
    const auto covers = [&](const VideoCommon::Extent3D& size) {
        const IR::ViewportsBlock::Viewport& viewport = viewports.viewports[0];
        if (viewports.whole_render_area != 0 ||
            viewport.swizzle[0] != IR::ViewportSwizzle::PositiveX ||
            (viewport.swizzle[1] != IR::ViewportSwizzle::PositiveY &&
             viewport.swizzle[1] != IR::ViewportSwizzle::NegativeY)) {
            return false;
        }
        float y = viewport.y;
        float height = viewport.height;
        if (viewport.swizzle[1] == IR::ViewportSwizzle::NegativeY) {
            y += height;
            height = -height;
        }
        const float w = static_cast<float>(size.width);
        const float h = static_cast<float>(size.height);
        return viewport.x == 0.0f && viewport.width == w && y == h && height == -h;
    };
    // An aliased slot drawn through scratch holds nothing of the image; another slot of
    // the same image may still hold it.
    return VideoCommon::Bindings::SelectAttachmentReads(
        m_texture_cache, reads, views, fragment.input_attachment_mask & ~scratch,
        ir_draw->raster->lower_left_origin != 0, covers,
        [](const ImageView&, const ImageView&, uint32_t) { return true; });
}

void RasterizerMetal::ConfigureGraphicsResources(
    GraphicsPipeline& pipeline, bool is_indexed,
    std::array<StageResources, NUM_PIPELINE_STAGES>& out, bool descriptors_synced,
    VtgStageBindings* vtg_bindings, GraphicsPipeline** out_pipeline) {

    const bool via_header_index = ir_draw->resource_tables->linked_samplers != 0;

    std::vector<VideoCommon::ImageViewInOut>& views = m_scratch_views;
    std::vector<VideoCommon::SamplerId>& samplers = m_scratch_samplers;
    views.clear();
    samplers.clear();

    Common::ScopedLockBoth lock{m_texture_cache.mutex, m_buffer_cache.mutex};

    if (!descriptors_synced) {
        m_texture_cache.SynchronizeGraphicsDescriptors();
    }
    const bool can_use_published = pipeline.HasStableBindings() && vtg_bindings == nullptr;
    const bool owns_buffer_state = can_use_published && pipeline.BindsOnlyUniformBuffers() &&
                                   m_buffer_cache.IsGraphicsStateOwner(&pipeline);
    if (!owns_buffer_state) {
        m_buffer_cache.SetUniformBuffersState(pipeline.EnabledUniformBufferMasks(),
                                              &pipeline.UniformBufferSizes());
    }

    const auto for_each_stage = [&](auto&& func) {
        for (size_t index = 0; index < NUM_PIPELINE_STAGES; ++index) {
            const PipelineStage metal_stage = static_cast<PipelineStage>(index);
            if (const CompactStageInfo* info = pipeline.StageInfo(metal_stage)) {
                func(index, MAXWELL_STAGE_INDEX[index], *info);
            }
        }
    };

    const uint64_t current_tick = m_scheduler.CurrentTick();
    VideoCommon::Bindings::Stamp published_now{};
    // Before the draw marks what it writes
    const uint64_t pre_content_version = m_buffer_cache.ContentVersion();
    VideoCommon::Bindings::Changes published_changes{};
    bool reused_published_textures = false;
    if (can_use_published) {
        published_now = VideoCommon::Bindings::CurrentStamp(*graphics, *gpu_memory, m_buffer_cache,
                                                            m_texture_cache, current_tick,
                                                            via_header_index);
        if (const GraphicsPipeline::PublishedHandles* const pub = pipeline.GetPublishedHandles();
            pub != nullptr && pub->valid) {
            published_changes = VideoCommon::Bindings::CompareWithBuffers(
                pub->stamp, pub->uniforms, published_now, *graphics, pipeline.WatchedSlots(),
                ~uint64_t{0}, m_buffer_cache);
            reused_published_textures =
                !published_changes.replace_all && !published_changes.textures;
        }
    }

    // The pointer tables change between draws of the same pipeline, so they are read each draw
    VideoCommon::PointerWindowBuilder::StageTables pointer_tables{};
    bool uses_pointer_windows = false;
    for_each_stage([&](size_t, size_t stage, const CompactStageInfo& info) {
        if (info.uses_pointer_windows) {
            pointer_tables[stage] = info.pointer_table_descriptors;
            uses_pointer_windows = true;
        }
    });
    if (uses_pointer_windows) {
        m_pointer_window_builder.Build(*gpu_memory, *graphics, pointer_tables,
                                       m_buffer_cache_runtime.GetStorageBufferAlignment(),
                                       m_pointer_windows);
    }

    m_sampler_cache.Reset();
    const bool memoize_samplers = m_sampler_cache.Enabled();
    const auto lookup_sampler = [&](uint32_t index) {
        return m_texture_cache.GetGraphicsSamplerId(index);
    };

    // Pixel local texture reads of the fragment stage: the view each one samples.
    boost::container::small_vector<VideoCommon::Bindings::AttachmentRead, 4> attachment_reads;
    constexpr size_t FRAGMENT_STAGE = static_cast<size_t>(PipelineStage::Fragment);
    constexpr size_t VERTEX_STAGE = static_cast<size_t>(PipelineStage::Vertex);
    constexpr uint32_t MAX_CACHED_ARRAY_COUNT = 16384;

    const uint64_t pre_fill_view_gen = m_texture_cache_runtime.ViewGeneration();
    const bool global_rescaling = m_texture_cache.IsRescaling();
    const bool has_vtg = pipeline.VtgParams() != nullptr;

    struct LargeDescRecord {
        LargeSet0ArrayCacheEntry* hit_entry{};
        uint32_t pushed_views{};
        bool can_cache{};
        GPUVAddr cbuf_addr{};
        const uint8_t* raw_cbuf_ptr{};
        uint32_t handle_or_const{};
    };
    boost::container::small_vector<LargeDescRecord, 32> large_desc_records;
    std::array<size_t, NUM_PIPELINE_STAGES> stage_view_end{};
    uint32_t direct_image_count = 0;
    uint32_t runtime_sampler_count = 0;
    const VideoCommon::RuntimeTextureTable* runtime_table = nullptr;

    if (reused_published_textures) {
        const GraphicsPipeline::PublishedHandles& pub = *pipeline.GetPublishedHandles();
        views.assign(pub.views.begin(), pub.views.end());
        if (published_changes.prepare_views) {
            m_texture_cache.PrepareImageViewsForSample(std::span(views.data(), views.size()));
            if (m_texture_cache.ViewBindingSignal() != published_now.view_binding) {
                reused_published_textures = false;
                views.clear();
            }
        }
    }
    if (reused_published_textures) {
        if (out_pipeline != nullptr && pipeline.HasNumericTypeBindings()) [[unlikely]] {
            if (GraphicsPipeline* const active = pipeline.ActiveNumericVariant()) {
                *out_pipeline = active;
            }
        }
        const GraphicsPipeline::PublishedHandles& pub = *pipeline.GetPublishedHandles();
        samplers.assign(pub.samplers.begin(), pub.samplers.end());
        stage_view_end = pub.stage_view_end;
        large_desc_records.resize(pub.large_desc_count);
        // Unbound even without descriptors: the last pipeline's storage buffers are still enabled
        for_each_stage([&](size_t, size_t stage, const CompactStageInfo& info) {
            VideoCommon::Bindings::BindStageStorageBuffers(
                m_buffer_cache, stage, info.storage_buffers_descriptors, m_pointer_windows);
        });
    } else {
        for_each_stage([&](size_t metal_index, size_t stage, const CompactStageInfo& info) {
            VideoCommon::Bindings::BindStageStorageBuffers(
                m_buffer_cache, stage, info.storage_buffers_descriptors, m_pointer_windows);

            const std::array<VideoCommon::IR::ConstantBuffer,
                             VideoCommon::IR::MaxConstantBuffers>& cbufs =
                graphics->constant_buffers[stage];
            VideoCommon::DescriptorCbufReader<18> cbuf_reader;
            using Bound = decltype(cbuf_reader.Bind(*gpu_memory, 0, 0, 0, 0));
            const auto bind = [&](uint32_t bank, uint32_t count) {
                if (bank >= cbufs.size()) {
                    return std::optional<Bound>{};
                }
                return std::optional<Bound>{cbuf_reader.Bind(*gpu_memory, bank, cbufs[bank].address,
                                                             static_cast<uint32_t>(cbufs[bank].size),
                                                             count)};
            };
            const auto add_views =
                [&]<typename Descriptor>(const std::vector<Descriptor>& descriptors, bool images) {
                    for (const Descriptor& desc : descriptors) {
                        bool blacklist = false;
                        if constexpr (requires { desc.is_written; }) {
                            blacklist = images && desc.is_written;
                        }
                        ForEachTextureHandle(desc, bind, via_header_index, [&](auto handle) {
                            views.push_back({.index = handle.first, .blacklist = blacklist});
                        });
                    }
                };

            add_views(info.texture_buffer_descriptors, false);
            add_views(info.image_buffer_descriptors, false);
            const bool track_stage_rescaling =
                global_rescaling && (!has_vtg || info.uses_rescaling_uniform);
            runtime_sampler_count = std::max(runtime_sampler_count, info.runtime_sampler_count);
            for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
                if (desc.is_direct) {
                    direct_image_count = std::max(direct_image_count, desc.count);
                    continue;
                }
                if (metal_index == FRAGMENT_STAGE && info.input_attachment_mask != 0 &&
                    desc.pixel_local_read != Shader::PixelLocalRead::None) {
                    attachment_reads.push_back({views.size(), desc.pixel_local_read});
                }
                if (metal_index != VERTEX_STAGE && desc.count >= 64 &&
                    desc.count <= MAX_CACHED_ARRAY_COUNT && desc.sources.empty() &&
                    !desc.has_index_cbuf && !pipeline.HasNumericTypeBindings()) {
                    const std::optional<Bound> primary = bind(desc.cbuf_index, desc.count);
                    const uint64_t needed_bytes =
                        static_cast<uint64_t>(desc.count - 1u) * desc.stride + sizeof(uint32_t);
                    if (primary && primary->span != nullptr && desc.cbuf_offset <= primary->size &&
                        needed_bytes <= primary->size - desc.cbuf_offset) {
                        uint32_t secondary = 0;
                        if (desc.has_secondary) {
                            if (const std::optional<Bound> sec_buf =
                                    bind(desc.secondary_cbuf_index, 1)) {
                                secondary = sec_buf->Read(desc.secondary_cbuf_offset);
                            }
                        }
                        uint32_t extra_or = 0;
                        if (!desc.extra_terms.empty()) [[unlikely]] {
                            for (const Shader::TextureHandleTerm& term : desc.extra_terms) {
                                if (term.shift_left >= 32) {
                                    continue;
                                }
                                if (const std::optional<Bound> extra_buf =
                                        bind(term.cbuf_index, 1)) {
                                    extra_or |=
                                        (extra_buf->Read(term.cbuf_offset) << term.shift_left) &
                                        term.mask;
                                }
                            }
                        }
                        const uint32_t handle_or_const =
                            (desc.has_secondary
                                 ? ((secondary << desc.secondary_shift_left) & desc.secondary_mask)
                                 : 0u) |
                            desc.handle_or_bits | extra_or;
                        const uint8_t* const raw_ptr = primary->span + desc.cbuf_offset;

                        LargeSet0ArrayCacheEntry* hit = nullptr;
                        for (LargeSet0ArrayCacheEntry& entry : m_large_set0_cache) {
                            if (entry.tick != current_tick ||
                                entry.view_generation != pre_fill_view_gen ||
                                entry.cbuf_addr != primary->address ||
                                entry.cbuf_offset != desc.cbuf_offset ||
                                entry.stride != desc.stride || entry.count != desc.count ||
                                entry.shift_left != desc.shift_left || entry.mask != desc.mask ||
                                entry.handle_or_const != handle_or_const ||
                                entry.type != desc.type ||
                                entry.is_multisample != desc.is_multisample ||
                                entry.dimensions_only != desc.dimensions_only ||
                                entry.via_header_index != via_header_index ||
                                entry.is_rescaling != track_stage_rescaling ||
                                entry.raw_handles.size() != desc.count) {
                                continue;
                            }
                            bool raw_match = true;
                            if (desc.stride == sizeof(uint32_t)) {
                                raw_match =
                                    std::memcmp(entry.raw_handles.data(), raw_ptr,
                                                static_cast<size_t>(desc.count) * sizeof(uint32_t)) == 0;
                            } else {
                                const uint32_t* const cached = entry.raw_handles.data();
                                const uint8_t* p = raw_ptr;
                                const size_t stride = desc.stride;
                                for (uint32_t e = 0; e < desc.count; ++e, p += stride) {
                                    uint32_t v = 0;
                                    std::memcpy(&v, p, sizeof(uint32_t));
                                    if (cached[e] != v) {
                                        raw_match = false;
                                        break;
                                    }
                                }
                            }
                            if (raw_match) {
                                hit = &entry;
                                break;
                            }
                        }
                        if (hit != nullptr) {
                            // Push only the deduplicated unique TIC/TSC handles so
                            // FillGraphicsImageViews, CheckFeedbackLoop, and GetGraphicsSamplerId
                            // still observe every silent guest TIC/TSC or texture update.
                            for (const uint32_t tic_idx : hit->unique_tic_indices) {
                                views.push_back(
                                    {.index = tic_idx, .dimensions_only = desc.dimensions_only});
                            }
                            for (const uint32_t tsc_idx : hit->unique_tsc_indices) {
                                samplers.push_back(
                                    memoize_samplers ? m_sampler_cache.Get(tsc_idx, lookup_sampler)
                                                     : lookup_sampler(tsc_idx));
                            }
                            large_desc_records.push_back(LargeDescRecord{
                                .hit_entry = hit,
                                .pushed_views = static_cast<uint32_t>(hit->unique_tic_indices.size()),
                                .can_cache = true,
                                .cbuf_addr = primary->address,
                                .raw_cbuf_ptr = raw_ptr,
                                .handle_or_const = handle_or_const,
                            });
                            continue;
                        }
                        // Miss on an eligible large cbuf array: decode handles directly from
                        // raw_ptr.
                        for (uint32_t element = 0; element < desc.count; ++element) {
                            uint32_t raw_val = 0;
                            std::memcpy(&raw_val,
                                        raw_ptr + static_cast<size_t>(element) * desc.stride,
                                        sizeof(uint32_t));
                            const uint32_t composed =
                                ((raw_val << desc.shift_left) & desc.mask) | handle_or_const;
                            const std::pair<uint32_t, uint32_t> handle =
                                Tegra::Texture::TexturePair(composed, via_header_index);
                            views.push_back({.index = handle.first,
                                             .dimensions_only = desc.dimensions_only});
                            samplers.push_back(memoize_samplers ? m_sampler_cache.Get(
                                                                      handle.second, lookup_sampler)
                                                                : lookup_sampler(handle.second));
                        }
                        large_desc_records.push_back(LargeDescRecord{
                            .hit_entry = nullptr,
                            .pushed_views = desc.count,
                            .can_cache = true,
                            .cbuf_addr = primary->address,
                            .raw_cbuf_ptr = raw_ptr,
                            .handle_or_const = handle_or_const,
                        });
                        continue;
                    }
                }
                const bool uses_dimensions_storage =
                    UsesDimensionsStorage(desc, metal_index == VERTEX_STAGE);
                ForEachTextureHandle(desc, bind, via_header_index, [&](auto handle) {
                    views.push_back({.index = handle.first,
                                     .dimensions_only = desc.dimensions_only,
                                     .uses_dimensions_storage = uses_dimensions_storage});
                    samplers.push_back(memoize_samplers
                                           ? m_sampler_cache.Get(handle.second, lookup_sampler)
                                           : lookup_sampler(handle.second));
                });
                large_desc_records.push_back(LargeDescRecord{.pushed_views = desc.count});
            }
            add_views(info.image_descriptors, true);
            stage_view_end[metal_index] = views.size();
        });

        m_texture_cache.FillGraphicsImageViews<true>(std::span(views.data(), views.size()));
        if (direct_image_count != 0 || runtime_sampler_count != 0) {
            // Metal prepares its framebuffer before binding textures, which consumes the dirty
            // flag.
            bool targets_changed = m_direct_table_rt_generation != m_rt_dirty_generation;
            m_direct_table_rt_generation = m_rt_dirty_generation;
            for (;;) {
                const uint64_t epoch = m_texture_cache.ImageViewEpoch();
                runtime_table = &m_texture_cache.PrepareGraphicsTextureTable(
                    direct_image_count, runtime_sampler_count, targets_changed);
                if (views.empty() || epoch == m_texture_cache.ImageViewEpoch()) {
                    break;
                }
                targets_changed = false;
                m_texture_cache.FillGraphicsImageViews<true>(std::span(views.data(), views.size()));
            }
        }
        if (out_pipeline != nullptr && pipeline.HasNumericTypeBindings()) [[unlikely]] {
            *out_pipeline = pipeline.ResolveNumericVariant(
                std::span<const VideoCommon::ImageViewInOut>(views.data(), views.size()),
                [&](VideoCommon::ImageViewId id) noexcept {
                    return m_texture_cache.GetImageView(id).format;
                });
            if (*out_pipeline == nullptr) {
                return;
            }
        }
    }

    if (!attachment_reads.empty()) {
        out[FRAGMENT_STAGE].reads_attachments = true;
        out[FRAGMENT_STAGE].attachment_reads = SelectAttachmentReads(
            *pipeline.StageInfo(PipelineStage::Fragment), attachment_reads,
            std::span(views.data(), views.size()),
            AliasScratch(m_render_pass.num_color, WrittenColorAttachments(pipeline)));
    }

    // A draw sampling a texture that is also an attachment of the open pass must
    // end the pass first: on tile-based hardware the attachment is still in tile
    // memory, so sampling it returns pre-pass contents.
    m_texture_cache.CheckFeedbackLoop(
        std::span<const VideoCommon::ImageViewInOut>(views.data(), views.size()));
    // What this draw reads through a table is unknown, and what it writes may have been read
    // before the guest's barrier.
    if (m_texture_cache_runtime.IsReadBarrierPending() &&
        (runtime_table != nullptr || pipeline.HasStorageWrites())) {
        m_scheduler.RequestOutsideRenderPassOperationContext();
    }

    {
        size_t texel_view_it = 0;
        for_each_stage([&](size_t metal_index, size_t stage, const CompactStageInfo& info) {
            m_buffer_cache.UnbindGraphicsTextureBuffers(stage);
            BindTexelBuffers(stage, info.texture_buffer_descriptors, info.image_buffer_descriptors,
                             std::span(views.data(), views.size()), texel_view_it);
            texel_view_it = stage_view_end[metal_index];
        });
    }

    // Before the index buffer is bound: Metal's restart index is fixed, and a
    // guest using a different one needs the buffer rewritten.
    m_buffer_cache_runtime.SetPrimitiveRestart(ir_draw->raster->primitive_restart != 0,
                                               ir_draw->raster->restart_index,
                                               ir_draw->command.args.topology);
    if (reused_published_textures && owns_buffer_state) {
        // The indirect arguments are resolved only while DrawIndirect has set them
        m_buffer_cache.UpdateGeometryBuffers(is_indexed, /*is_indirect=*/true);
        for_each_stage([&](size_t, size_t stage, const CompactStageInfo&) {
            if (published_changes.uniforms[stage] != 0) {
                m_buffer_cache.UpdateUniformBuffersMask(stage, published_changes.uniforms[stage]);
            }
        });
        // A buffer joined meanwhile cleared the bindings of the slots kept from the last draw
        if (m_buffer_cache.BindingSignal() != published_now.buffer_binding) {
            m_buffer_cache.UpdateGraphicsBuffers(is_indexed);
        }
    } else {
        m_buffer_cache.UpdateGraphicsBuffers(is_indexed);
        if (can_use_published && pipeline.BindsOnlyUniformBuffers()) {
            m_buffer_cache.SetGraphicsStateOwner(&pipeline);
        }
    }
    m_buffer_cache.BindHostGeometryBuffers(is_indexed);
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        if (ir_draw != nullptr) {
            const VideoCommon::IR::DepthStencilBlock& ds = *ir_draw->depth_stencil;
            m_buffer_cache.RecordGraphicsBufferAccesses(is_indexed, true,
                                                        ir_draw->transform_feedback->enable != 0);
            m_texture_cache.RecordGraphicsImageAccesses(
                std::span<const VideoCommon::ImageViewInOut>(views.data(), views.size()),
                WrittenColorAttachments(pipeline), ds.depth_test != 0 || ds.stencil_test != 0,
                ds.depth_write != 0 || ds.stencil_test != 0, direct_image_count != 0);
        }
    }

    if (can_use_published) {
        const uint64_t post_view_binding = m_texture_cache.ViewBindingSignal();
        const uint64_t post_view_content = m_texture_cache.ViewContentSignal();
        GraphicsPipeline::PublishedHandles& pub = pipeline.EnsurePublishedHandles();
        pub.stamp = published_now;
        pub.stamp.view_binding =
            m_texture_cache.GraphicsTablesTracked() ? post_view_binding : 0;
        pub.stamp.view_content = post_view_content;
        pub.stamp.buffer_binding = m_buffer_cache.BindingSignal();
        pub.stamp.buffer_content = m_buffer_cache.ContentSignal();
        VideoCommon::Bindings::TakeWatchedUniforms(pub.uniforms, pipeline.WatchedSlots(), *graphics,
                                                   pub.stamp.mapping, m_buffer_cache);
        if (pub.stamp.buffer_content != published_now.buffer_content &&
            VideoCommon::Bindings::ExpireWrittenEphemeralUniforms(
                pub.uniforms, pipeline.WatchedSlots(), m_buffer_cache, pre_content_version,
                reused_published_textures ? uint64_t{0} : ~uint64_t{0})) [[unlikely]] {
            pub.stamp.buffer_content = published_now.buffer_content;
        }
        if (!reused_published_textures) {
            pub.views.assign(views.begin(), views.end());
            pub.samplers.assign(samplers.begin(), samplers.end());
            pub.stage_view_end = stage_view_end;
            pub.large_desc_count = static_cast<uint32_t>(large_desc_records.size());
        }
        pub.valid = true;
    }

    // The draw runs on the variant for the types of its textures: it has its own state and slots
    const GraphicsPipeline& draw_pipeline =
        out_pipeline != nullptr && *out_pipeline != nullptr ? **out_pipeline : pipeline;
    const VtgEmulation* const vtg = draw_pipeline.VtgParams();
    VtgArguments vtg_arguments;
    if (vtg != nullptr && vtg_bindings != nullptr) {
        vtg_bindings->runs = PrepareVtgDispatch(*vtg, *vtg_bindings, vtg_arguments);
        if (!vtg_bindings->runs) {
            return;
        }
    }

    const bool is_rescaling = m_texture_cache.IsRescaling();
    RescalingMasks shared_rescaling{};
    bool any_non_vtg_rescaling = false;

    size_t view_it = 0;
    size_t sampler_it = 0;
    size_t large_rec_it = 0;
    for_each_stage([&](size_t metal_index, size_t stage, const CompactStageInfo& info) {
        out[metal_index].uses_rescaling = info.uses_rescaling_uniform;
        out[metal_index].rescaling_masks.fill(0);
        out[metal_index].reads_gpu_texture = false;
        const bool is_vertex_stage = metal_index == static_cast<size_t>(PipelineStage::Vertex);
        // Non-VTG Vertex and Fragment share one EmitSPIRV Bindings counter; VTG
        // stages each compile with their own zero-based Bindings counter.
        RescalingMasks stage_rescaling{};
        RescalingMasks& active_rescaling =
            vtg == nullptr ? shared_rescaling : stage_rescaling;
        const bool track_stage_rescaling =
            is_rescaling && (vtg == nullptr || info.uses_rescaling_uniform);
        if (vtg == nullptr && info.uses_rescaling_uniform) {
            any_non_vtg_rescaling = true;
        }

        DirectTable direct_table;
        if (runtime_table != nullptr) {
            direct_table =
                BuildDirectTextureTable(info, *runtime_table, track_stage_rescaling, false);
            out[metal_index].table_argument_buffer = direct_table.buffer;
        }

        m_argument_buffer.Reset();
        m_argument_buffer.Reserve(
            draw_pipeline.ExpectedArgumentSlots(static_cast<PipelineStage>(metal_index)));
        m_buffer_cache_runtime.ClearPendingBindings();

        const size_t first_view = view_it;
        m_buffer_cache.BindHostStageBuffers(stage);
        const std::span<const BufferBinding> pending = m_buffer_cache_runtime.GetPendingBindings();
        const uint64_t sizes = info.needs_storage_buffer_sizes ? BuildStorageBufferSizes() : 0;

        for (const BufferBinding& bound : pending) {
            if (bound.gpu_address != 0) {
                m_argument_buffer.AddBufferAddress(bound.gpu_address + bound.offset);
            } else if (bound.is_written) {
                m_argument_buffer.AddStorageBuffer(bound.buffer, bound.offset, bound.size, true);
            } else {
                m_argument_buffer.AddUniformBuffer(bound.buffer, bound.offset, bound.size);
            }
        }

        if (vtg != nullptr) {
            if (metal_index == static_cast<size_t>(PipelineStage::Vertex)) {
                for (const uint64_t addr : vtg_arguments.vertex) {
                    m_argument_buffer.AddBufferAddress(addr);
                }
            } else if (metal_index == static_cast<size_t>(PipelineStage::Geometry)) {
                for (const uint64_t addr : vtg_arguments.geometry) {
                    m_argument_buffer.AddBufferAddress(addr);
                }
            }
        }

        AddTexelBufferArguments(info.texture_buffer_descriptors, info.image_buffer_descriptors,
                                view_it);
        const ImageView& null_view = m_texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
        const uint64_t view_gen = m_texture_cache_runtime.ViewGeneration();
        size_t direct_index = 0;
        VideoCommon::SamplerId last_sampler_id{UINT32_MAX};
        const Sampler* last_sampler_ptr = nullptr;
        uint64_t last_default_sampler_res_id = 0;
        boost::container::small_vector<uint64_t, 64> array_samplers;
        for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
            bool desc_rescaled = false;
            if (desc.is_direct) {
                if (is_vertex_stage && !out[metal_index].reads_gpu_texture &&
                    runtime_table != nullptr) {
                    // GPU writes can change the vertex barrier without replacing any view.
                    for (const auto& [index, id] : runtime_table->images) {
                        if (index >= desc.count) {
                            break;
                        }
                        if (m_texture_cache.IsImageGpuModified(
                                m_texture_cache.GetImageView(id).image_id)) {
                            out[metal_index].reads_gpu_texture = true;
                            break;
                        }
                    }
                }
                if (track_stage_rescaling) {
                    active_rescaling.PushTexture(direct_index < direct_table.rescaled.size() &&
                                                 direct_table.rescaled[direct_index]);
                }
                ++direct_index;
                continue;
            }
            const LargeDescRecord& large_rec = large_desc_records[large_rec_it++];
            const bool use_slots = draw_pipeline.UsesSlotTables() && desc.count >= 64;
            const bool uses_dims = UsesDimensionsStorage(desc, is_vertex_stage);
            const auto resolve_image = [&](VideoCommon::ImageViewId id, ImageView& view) -> uint64_t {
                if (uses_dims && view.image_id &&
                    m_texture_cache.IsBoundRenderTarget(view.image_id)) {
                    return view.DimensionsResourceId(m_texture_cache_runtime);
                }
                return use_slots ? m_texture_cache_runtime.SampledImageId(id, view, desc)
                                 : view.ResourceId(desc.type, desc.is_multisample);
            };
            const auto resolve_sampler = [&](VideoCommon::SamplerId id, const ImageView& view) {
                MTL::SamplerState* const state = SamplerFor(*last_sampler_ptr, view);
                return use_slots ? m_texture_cache_runtime.SampledSamplerId(id, *last_sampler_ptr, state)
                                 : last_sampler_ptr->ResourceId(state);
            };
            if (large_rec.hit_entry != nullptr) {
                LargeSet0ArrayCacheEntry& entry = *large_rec.hit_entry;
                const size_t u_tic = entry.unique_tic_indices.size();
                const size_t u_tsc = entry.unique_tsc_indices.size();
                bool match = entry.view_generation == view_gen;
                if (match) {
                    for (size_t u = 0; u < u_tic; ++u) {
                        if (views[view_it + u].id != entry.unique_view_ids[u]) {
                            match = false;
                            break;
                        }
                    }
                }
                if (match) {
                    for (size_t u = 0; u < u_tsc; ++u) {
                        if (samplers[sampler_it + u] != entry.unique_sampler_ids[u]) {
                            match = false;
                            break;
                        }
                    }
                }
                if (match) {
                    m_argument_buffer.AddRawSlots(entry.slots, entry.slots_hash);
                    view_it += u_tic;
                    sampler_it += u_tsc;
                    if (track_stage_rescaling) {
                        active_rescaling.PushTexture(entry.desc_rescaled);
                    }
                    continue;
                }
                // Silent guest TIC/TSC edit or view generation bump: rebuild entry.slots
                // directly from the freshly-resolved unique views & samplers without
                // re-reading cbuf memory or re-running FillGraphicsImageViews.
                const uint64_t null_tex_id = null_view.ResourceId(desc.type, desc.is_multisample);
                bool any_volume_copy = false;
                for (size_t u = 0; u < u_tic; ++u) {
                    entry.unique_view_ids[u] = views[view_it + u].id;
                }
                for (size_t u = 0; u < u_tsc; ++u) {
                    entry.unique_sampler_ids[u] = samplers[sampler_it + u];
                }
                view_it += u_tic;
                sampler_it += u_tsc;
                entry.slots.resize(static_cast<size_t>(desc.count) * 2u);
                for (uint32_t element = 0; element < desc.count; ++element) {
                    const VideoCommon::ImageViewId view_id =
                        entry.unique_view_ids[entry.elem_to_unique_tic[element]];
                    const VideoCommon::SamplerId sampler_id =
                        entry.unique_sampler_ids[entry.elem_to_unique_tsc[element]];
                    if (sampler_id != last_sampler_id) {
                        last_sampler_id = sampler_id;
                        last_sampler_ptr = &m_texture_cache.GetSampler(sampler_id);
                        last_default_sampler_res_id =
                            last_sampler_ptr->ResourceId(last_sampler_ptr->Handle());
                    }
                    uint64_t texture_id = null_tex_id;
                    uint64_t sampler_id_value = last_default_sampler_res_id;
                    if (view_id) {
                        ImageView& view = m_texture_cache.GetImageView(view_id);
                        if (track_stage_rescaling) {
                            desc_rescaled |= m_texture_cache.IsRescaling(view);
                        }
                        any_volume_copy |= view.HasVolumeCopy();
                        const uint64_t resolved_id = resolve_image(view_id, view);
                        if (desc.samples_from_binding) [[unlikely]] {
                            VideoCommon::CheckQueriedTextureSamples(desc.is_multisample,
                                                                    view.Samples());
                        }
                        if (resolved_id != 0) {
                            texture_id = resolved_id;
                            sampler_id_value = resolve_sampler(sampler_id, view);
                        }
                    }
                    entry.slots[element] = texture_id;
                    entry.slots[static_cast<size_t>(desc.count) + element] =
                        texture_id != 0 ? sampler_id_value : 0;
                }
                entry.slots_hash =
                    Common::CityHash64(reinterpret_cast<const char*>(entry.slots.data()),
                                       entry.slots.size() * sizeof(uint64_t));
                entry.desc_rescaled = desc_rescaled;
                m_argument_buffer.AddRawSlots(entry.slots, entry.slots_hash);
                if (!any_volume_copy) {
                    entry.view_generation = m_texture_cache_runtime.ViewGeneration();
                } else {
                    entry.tick = 0;
                    entry.count = 0;
                }
                if (track_stage_rescaling) {
                    active_rescaling.PushTexture(desc_rescaled);
                }
                continue;
            }
            const size_t array_start_view = view_it;
            const size_t array_start_sampler = sampler_it;
            const uint64_t null_tex_id = null_view.ResourceId(desc.type, desc.is_multisample);
            bool any_volume_copy = false;
            LargeSet0ArrayCacheEntry* fill_slot = nullptr;
            // SPIRV-Cross lays out combined sampled-image arrays in Tier 2 argument
            // buffers as two contiguous arrays: `array<texture, N> [[id(b)]]` followed
            // by `array<sampler, N> [[id(b + N)]]`, NOT interleaved (tex_i, smplr_i).
            const bool is_array = desc.count > 1;
            if (large_rec.can_cache) {
                for (size_t tries = 0; tries < m_large_set0_cache.size(); ++tries) {
                    LargeSet0ArrayCacheEntry* candidate =
                        &m_large_set0_cache[m_large_set0_cache_next++ &
                                            (m_large_set0_cache.size() - 1)];
                    bool in_use = false;
                    for (size_t r = large_rec_it; r < large_desc_records.size(); ++r) {
                        if (large_desc_records[r].hit_entry == candidate) {
                            in_use = true;
                            break;
                        }
                    }
                    if (!in_use) {
                        fill_slot = candidate;
                        break;
                    }
                }
                if (fill_slot != nullptr) {
                    fill_slot->slots.resize(static_cast<size_t>(desc.count) * 2u);
                }
            }
            if (fill_slot == nullptr && is_array) {
                array_samplers.clear();
                array_samplers.reserve(desc.count);
            }
            for (uint32_t element = 0; element < desc.count; ++element) {
                const VideoCommon::ImageViewId view_id = views[view_it++].id;
                const VideoCommon::SamplerId sampler_id = samplers[sampler_it++];
                // Resource IDs come cached from the view and the sampler: asking the
                // Metal objects is an Objective-C call per bound texture.
                // NULL_SAMPLER_ID (slot 0) is a valid default sampler; never write 0
                // into a Metal 4 argument buffer, or sampling through it hangs the GPU.
                if (sampler_id != last_sampler_id) {
                    last_sampler_id = sampler_id;
                    last_sampler_ptr = &m_texture_cache.GetSampler(sampler_id);
                    last_default_sampler_res_id =
                        last_sampler_ptr->ResourceId(last_sampler_ptr->Handle());
                }
                uint64_t texture_id = null_tex_id;
                uint64_t sampler_id_value = last_default_sampler_res_id;
                if (view_id) {
                    ImageView& view = m_texture_cache.GetImageView(view_id);
                    if (is_vertex_stage && !desc.dimensions_only &&
                        m_texture_cache.IsImageGpuModified(view.image_id)) {
                        out[metal_index].reads_gpu_texture = true;
                    }
                    if (track_stage_rescaling) {
                        desc_rescaled |= m_texture_cache.IsRescaling(view);
                    }
                    if (fill_slot != nullptr) {
                        any_volume_copy |= view.HasVolumeCopy();
                    }
                    const uint64_t resolved_id = resolve_image(view_id, view);
                    if (desc.samples_from_binding) [[unlikely]] {
                        VideoCommon::CheckQueriedTextureSamples(desc.is_multisample,
                                                                view.Samples());
                    }
                    if (resolved_id != 0) {
                        texture_id = resolved_id;
                        sampler_id_value = resolve_sampler(sampler_id, view);
                    }
                }
                if (fill_slot != nullptr) {
                    fill_slot->slots[element] = texture_id;
                    fill_slot->slots[static_cast<size_t>(desc.count) + element] =
                        texture_id != 0 ? sampler_id_value : 0;
                } else if (is_array) {
                    m_argument_buffer.AddSlot(texture_id);
                    array_samplers.push_back(texture_id != 0 ? sampler_id_value : 0);
                } else {
                    m_argument_buffer.AddTextureIds(texture_id, sampler_id_value);
                }
            }
            if (fill_slot != nullptr) {
                fill_slot->slots_hash =
                    Common::CityHash64(reinterpret_cast<const char*>(fill_slot->slots.data()),
                                       fill_slot->slots.size() * sizeof(uint64_t));
                m_argument_buffer.AddRawSlots(fill_slot->slots, fill_slot->slots_hash);
                if (!any_volume_copy) {
                    fill_slot->tick = current_tick;
                    fill_slot->view_generation = m_texture_cache_runtime.ViewGeneration();
                    fill_slot->cbuf_addr = large_rec.cbuf_addr;
                    fill_slot->cbuf_offset = desc.cbuf_offset;
                    fill_slot->stride = desc.stride;
                    fill_slot->count = desc.count;
                    fill_slot->shift_left = desc.shift_left;
                    fill_slot->mask = desc.mask;
                    fill_slot->handle_or_const = large_rec.handle_or_const;
                    fill_slot->type = desc.type;
                    fill_slot->is_multisample = desc.is_multisample;
                    fill_slot->dimensions_only = desc.dimensions_only;
                    fill_slot->via_header_index = via_header_index;
                    fill_slot->is_rescaling = track_stage_rescaling;
                    fill_slot->desc_rescaled = desc_rescaled;
                    // Extract only the strided uint32_t handle words (not unrelated struct
                    // padding between elements) and build deduplicated unique TIC/TSC
                    // tables for O(U) re-verification on subsequent draws.
                    fill_slot->raw_handles.resize(desc.count);
                    fill_slot->unique_tic_indices.clear();
                    fill_slot->unique_tsc_indices.clear();
                    fill_slot->unique_view_ids.clear();
                    fill_slot->unique_sampler_ids.clear();
                    fill_slot->elem_to_unique_tic.resize(desc.count);
                    fill_slot->elem_to_unique_tsc.resize(desc.count);
                    std::unordered_map<uint32_t, uint16_t> tic_map;
                    std::unordered_map<uint32_t, uint16_t> tsc_map;
                    const uint8_t* p = large_rec.raw_cbuf_ptr;
                    const size_t stride = desc.stride;
                    for (uint32_t e = 0; e < desc.count; ++e, p += stride) {
                        uint32_t raw_val = 0;
                        std::memcpy(&raw_val, p, sizeof(uint32_t));
                        fill_slot->raw_handles[e] = raw_val;
                        const uint32_t composed =
                            ((raw_val << desc.shift_left) & desc.mask) | large_rec.handle_or_const;
                        const std::pair<uint32_t, uint32_t> handle =
                            Tegra::Texture::TexturePair(composed, via_header_index);
                        auto [tit, tinserted] = tic_map.emplace(
                            handle.first, static_cast<uint16_t>(fill_slot->unique_tic_indices.size()));
                        if (tinserted) {
                            fill_slot->unique_tic_indices.push_back(handle.first);
                            fill_slot->unique_view_ids.push_back(views[array_start_view + e].id);
                        }
                        fill_slot->elem_to_unique_tic[e] = tit->second;

                        auto [sit, sinserted] = tsc_map.emplace(
                            handle.second, static_cast<uint16_t>(fill_slot->unique_tsc_indices.size()));
                        if (sinserted) {
                            fill_slot->unique_tsc_indices.push_back(handle.second);
                            fill_slot->unique_sampler_ids.push_back(
                                samplers[array_start_sampler + e]);
                        }
                        fill_slot->elem_to_unique_tsc[e] = sit->second;
                    }
                } else {
                    fill_slot->tick = 0;
                    fill_slot->count = 0;
                }
            } else if (is_array) {
                m_argument_buffer.AddRawSlots(array_samplers);
            }
            if (track_stage_rescaling) {
                active_rescaling.PushTexture(desc_rescaled);
            }
        }
        AddImageArguments(info.image_descriptors, std::span(views.data(), views.size()), view_it,
                          null_view, track_stage_rescaling ? &active_rescaling : nullptr,
                          is_vertex_stage ? &out[metal_index].reads_gpu_texture : nullptr);

        if (vtg != nullptr && track_stage_rescaling) {
            out[metal_index].rescaling_masks = stage_rescaling.Data();
        }
        if (vtg != nullptr && metal_index != static_cast<size_t>(PipelineStage::Fragment)) {
            // After the bindings: they can record copies and uploads
            const std::span stage_views = std::span(views).subspan(first_view, view_it - first_view);
            out[metal_index].can_run_ahead =
                runtime_table == nullptr && info.image_descriptors.empty() &&
                info.image_buffer_descriptors.empty() &&
                std::ranges::none_of(pending,
                                     [this](const BufferBinding& bound) {
                                         return bound.is_written ||
                                                m_scheduler.IsBufferWritten(bound.buffer);
                                     }) &&
                !m_buffer_cache.TextureBuffersWrittenInSubmission(stage) &&
                !m_texture_cache.AreViewsWrittenInSubmission(stage_views) &&
                std::ranges::none_of(stage_views, [this](const VideoCommon::ImageViewInOut& view) {
                    // Its copy is refreshed by commands of its own
                    return m_texture_cache.GetImageView(view.id).HasVolumeCopy();
                });
        }

        if (info.needs_storage_buffer_sizes) {
            if (sizes == 0) {
                out[metal_index].resources_failed = true;
                return;
            }
            m_argument_buffer.AddBufferAddress(sizes);
        }
        // Nothing in Metal checks that the slots written line up with the ones
        // the shader declares, a mismatch silently samples the wrong resource.
        const uint32_t expected =
            draw_pipeline.ExpectedArgumentSlots(static_cast<PipelineStage>(metal_index));
        const uint32_t written = m_argument_buffer.SlotCount();
        if (expected != written) {
            static std::atomic<uint32_t> warned{0};
            if (warned++ < 8) {
                static constexpr std::array<const char*, NUM_PIPELINE_STAGES> NAMES{
                    "vertex", "fragment", "geometry"};
                LOG_WARNING(Render_Metal,
                            "Argument buffer slot mismatch on {} stage: shader declares {}, "
                            "wrote {}",
                            NAMES[metal_index], expected, written);
            }
        }

        out[metal_index].argument_buffer = m_argument_buffer.Build();
        // A failed Build leaves no buffer, and the draw path only rebinds when
        // there IS one - so the stage would keep the previous draw's.
        if (m_argument_buffer.SlotCount() != 0 &&
            out[metal_index].argument_buffer.buffer == nullptr) {
            out[metal_index].resources_failed = true;
        }

        const uint32_t expected_table =
            draw_pipeline.ExpectedTableArgumentSlots(static_cast<PipelineStage>(metal_index));
        if (draw_pipeline.IsBuilt() && expected_table != direct_table.slot_count) {
            static std::atomic<uint32_t> warned{0};
            if (warned++ < 8) {
                LOG_WARNING(Render_Metal,
                            "Table argument buffer mismatch on stage {}: expected={}, wrote={}",
                            metal_index, expected_table, direct_table.slot_count);
            }
            out[metal_index].resources_failed = true;
        }
        out[metal_index].resources_failed |=
            direct_table.slot_count != 0 && direct_table.buffer.buffer == nullptr;
    });

    if (vtg == nullptr && is_rescaling && any_non_vtg_rescaling) {
        const std::array<uint32_t, 6>& masks = shared_rescaling.Data();
        for (StageResources& stage_res : out) {
            if (stage_res.uses_rescaling) {
                stage_res.rescaling_masks = masks;
            }
        }
    }

    if (vtg != nullptr && vtg_bindings != nullptr && vtg_bindings->runs) {
        m_argument_buffer.Reset();
        m_argument_buffer.AddBufferAddress(vtg_bindings->geometry_out.gpu_address);
        vtg_bindings->passthrough_arg_buffer = m_argument_buffer.Build();
    }
}

} // namespace Metal
