// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <memory>
#include <mutex>
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/renderer_vulkan/present/scale_trace.h"
#include "yuzu_video_core/renderer_vulkan/present/scale_capture.h"
#include <optional>

#include "yuzu_video_core/renderer_vulkan/draw_params.h"
#include "yuzu_video_core/renderer_vulkan/renderer_vulkan.h"

#include "common/asserts.h"
#include <cstring>
#include "common/scope_exit.h"
#include "module_common/log.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "video_settings.h"
#include "yuzu_video_core/buffer_cache/buffer_cache.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/engines/fast_copy.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/guest_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "yuzu_video_core/renderer_vulkan/vk_depth_stencil_download.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_draw_state.h"
#include "yuzu_video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_query_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_rasterizer.h"
#ifdef NXEMU_VK_PASS_PROFILE
#include "yuzu_video_core/renderer_vulkan/vk_gpu_timer.h"
#endif
#include "yuzu_video_core/renderer_vulkan/vk_scheduler.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_state_tracker.h"
#include "yuzu_video_core/renderer_vulkan/vk_texture_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_update_descriptor.h"
#include "yuzu_video_core/shader_cache.h"
#include "yuzu_video_core/texture_cache/texture_cache_base.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
using VideoCommon::ImageViewId;
using VideoCommon::ImageViewType;

namespace {
// Any intervening state, query, barrier or render pass command ends the batch.
struct IndexedDrawBatch {
    static constexpr uint32_t MaxBatchCount = 128;
    const GraphicsPipeline* pipeline;
    uint32_t instances;
    uint32_t first_instance;
    uint32_t count;
    uint32_t pad{};

    bool CanAppend(const IndexedDrawBatch& next) const noexcept {
        return pipeline == next.pipeline && instances == next.instances &&
               first_instance == next.first_instance;
    }

    void operator()(vk::CommandBuffer cmdbuf, vk::CommandBuffer,
                    const VkMultiDrawIndexedInfoEXT* draws, size_t draw_count) const {
        if (!pipeline->IsBuilt()) {
            return;
        }
        if (draw_count == 1) {
            cmdbuf.DrawIndexed(draws[0].indexCount, instances, draws[0].firstIndex,
                               draws[0].vertexOffset, first_instance);
        } else {
            cmdbuf.DrawMultiIndexed(draws, static_cast<uint32_t>(draw_count), instances,
                                    first_instance);
        }
    }
};

struct NonIndexedDrawBatch {
    static constexpr uint32_t MaxBatchCount = 128;
    const GraphicsPipeline* pipeline;
    uint32_t instances;
    uint32_t first_instance;
    uint32_t count;
    uint32_t pad{};

    bool CanAppend(const NonIndexedDrawBatch& next) const noexcept {
        return pipeline == next.pipeline && instances == next.instances &&
               first_instance == next.first_instance;
    }

    void operator()(vk::CommandBuffer cmdbuf, vk::CommandBuffer,
                    const VkMultiDrawInfoEXT* draws, size_t draw_count) const {
        if (!pipeline->IsBuilt()) {
            return;
        }
        if (draw_count == 1) {
            cmdbuf.Draw(draws[0].vertexCount, instances, draws[0].firstVertex, first_instance);
        } else {
            cmdbuf.DrawMulti(draws, static_cast<uint32_t>(draw_count), instances, first_instance);
        }
    }
};

Region2D ToRegion(const VkRect2D& rect) {
    return {
        Offset2D{.x = rect.offset.x, .y = rect.offset.y},
        Offset2D{.x = rect.offset.x + static_cast<int32_t>(rect.extent.width),
                 .y = rect.offset.y + static_cast<int32_t>(rect.extent.height)},
    };
}

} // Anonymous namespace

RasterizerVulkan::RasterizerVulkan(Core::Frontend::EmuWindow& emu_window_, Tegra::GPU& gpu_,
                                   Tegra::MaxwellDeviceMemoryManager& device_memory_,
                                   const Device& device_, MemoryAllocator& memory_allocator_,
                                   StateTracker& state_tracker_, Scheduler& scheduler_)
    : gpu{gpu_}, device_memory{device_memory_}, device{device_},
      has_dynamic_vertex_input{SupportsDirectVertexInput(device)},
      track_depth_bias_topology{device.IsExtExtendedDynamicStateSupported() &&
                                device.IsExtExtendedDynamicState2Supported()},
      dynamic_mask{StateTracker::DynamicMask(
          device.IsExtExtendedDynamicStateSupported(), device.IsExtExtendedDynamicState2Supported(),
          device.IsExtExtendedDynamicState2ExtrasSupported(),
          device.IsExtExtendedDynamicState3Supported(), has_dynamic_vertex_input)},
      memory_allocator{memory_allocator_}, state_tracker{state_tracker_}, scheduler{scheduler_},
      staging_pool(device, memory_allocator, scheduler),
      indirect_scratch(device, scheduler, staging_pool), descriptor_pool(device, scheduler),
      guest_descriptor_queue(device, scheduler), compute_pass_descriptor_queue(device, scheduler),
      blit_image(device, scheduler, state_tracker, descriptor_pool), render_pass_cache(device),
      texture_cache_runtime{
          device,     scheduler,         memory_allocator, staging_pool,
          blit_image, render_pass_cache, descriptor_pool,  compute_pass_descriptor_queue},
      texture_cache(texture_cache_runtime, device_memory),
      buffer_cache_runtime(device, memory_allocator, scheduler, staging_pool,
                           guest_descriptor_queue, compute_pass_descriptor_queue, descriptor_pool),
      buffer_cache(device_memory, buffer_cache_runtime, coherence_manager, coherence_mode),
      query_cache_runtime(this, device_memory, buffer_cache, device, memory_allocator, scheduler,
                          staging_pool, compute_pass_descriptor_queue, descriptor_pool),
      query_cache(gpu, *this, device_memory, query_cache_runtime),
      pipeline_cache(device_memory, device, scheduler, descriptor_pool, guest_descriptor_queue,
                     render_pass_cache, buffer_cache, texture_cache, gpu.ShaderNotify(),
                     staging_pool),
      accelerate_dma(buffer_cache, texture_cache, scheduler),
      fence_manager(*this, gpu, texture_cache, buffer_cache, query_cache, scheduler) {
    state_tracker.Configure(pipeline_cache.Features());
    scheduler.SetQueryCache(query_cache);
    pipeline_cache.SetBeforeBlockingLookup([this] { ReleaseDrawLocks(); });
    ConnectCaches();
    texture_cache.SetCpuReadTextures(gpu.CpuReadTextures());
    query_cache.SetCoherenceManager(&coherence_manager);
}

RasterizerVulkan::~RasterizerVulkan() {
    DisconnectCaches();
}

template <typename Func>
void RasterizerVulkan::PrepareDraw(DrawArguments arguments, Func&& draw_func) {
    const VideoCommon::IR::DrawBlocks& blocks = *ir_draw;
    const bool is_indexed = blocks.command.args.indexed != 0;
    SCOPE_EXIT {
        // Sync requests may wait for threads that take the cache locks
        if (gpu.HasTickWork()) {
            ReleaseDrawLocks();
            gpu.TickWork();
        }
    };
    if (OthersWaitForDrawLocks()) {
        ReleaseDrawLocks();
    }
    FlushWork(ir_draw);
    gpu_memory->FlushCaching();

    query_cache.NotifySegment(true);

    ++frame_draws;
    const bool is_indirect_draw = arguments == DrawArguments::Indirect;
    GraphicsPipeline* pipeline{pipeline_cache.CurrentGraphicsPipeline(is_indirect_draw)};
    if (!pipeline) {
        if (!pipeline_cache.SkippedUnfinished()) {
            return;
        }
        // Skipping a draw whose pipeline is still compiling only hides it until a later frame
        // draws it again. A target not drawn in most recent frames may be drawn only this once
        // (a texture the game renders once and keeps), so the draw waits for its pipeline.
        const bool has_depth =
            blocks.targets->depth_format != VideoCore::Surface::PixelFormat::Invalid;
        const bool is_3d_or_large_draw =
            has_depth || is_indirect_draw || blocks.command.args.count > 6;
        bool can_skip{};
        if (is_3d_or_large_draw) {
            std::scoped_lock lock{texture_cache.mutex};
            texture_cache.UpdateRenderTargets(false);
            can_skip = texture_cache.RenderTargetsDrawnBefore();
        }
        if (can_skip) {
            ++frame_skipped_draws;
            return;
        }
        pipeline = pipeline_cache.WaitForCurrentGraphicsPipeline();
        if (!pipeline) {
            return;
        }
    }
    // Other threads share the cache locks, so taking and releasing them costs a draw ~400 ns
    if (!std::exchange(draw_locks_kept, false)) {
        Common::LockBoth(buffer_cache.mutex, texture_cache.mutex);
    }
    SCOPE_EXIT {
        draw_locks_kept = true;
        if (++draws_under_locks == MAX_DRAWS_UNDER_LOCKS || OthersWaitForDrawLocks()) {
            ReleaseDrawLocks();
        }
    };
    // update engine as channel may be different.
    pipeline->SetEngine(graphics, gpu_memory);
    pipeline->SetVtgInstanceCount(std::exchange(vtg_instance_count, 0));
    pipeline->SetVtgIndirect(std::exchange(vtg_indirect, false), vtg_indirect_instance_mask);
    pipeline->SetBlocks(blocks);
    // Update the guest counter state before Configure opens the draw's render pass.
    // Host queries begin/end within that pass and accumulate across pass boundaries.
    query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64,
                              blocks.raster->count_samples != 0);
    if (pipeline->WritesStorage() || blocks.transform_feedback->enable != 0) {
        has_storage_writes = true;
    }
    // What this draw reads through a table is unknown, and what it writes may have been read
    // before the guest's barrier.
    if (texture_cache_runtime.IsReadBarrierPending() &&
        (has_storage_writes || pipeline->ImageWriteStages() != 0 || pipeline->UsesTextureTable())) {
        scheduler.RequestOutsideRenderPassOperationContext();
    }
    buffer_cache_runtime.BeginIndexBinding(is_indexed && !is_indirect_draw &&
                                           !pipeline->IsVtgAsCompute() &&
                                           !pipeline->IsTransformFeedbackEmulated());
    VideoCommon::Coherence::ScopedDependencyCommand dep_cmd;
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        dep_cmd.Begin(&coherence_manager.Dependencies(),
                      VideoCommon::Coherence::CommandDescriptor{
                          .kind = is_indirect_draw ? VideoCommon::Coherence::CommandClass::DrawIndirect
                                                   : VideoCommon::Coherence::CommandClass::Draw,
                          .tick = scheduler.CurrentTick(),
                          .mapping_gen = coherence_manager.MappingGeneration(),
                          .gpu_mapping_gen = gpu_memory ? gpu_memory->MappingGeneration() : 0,
                      });
    }
    const uint64_t start_tick = scheduler.CurrentTick();
    SCOPE_EXIT {
        buffer_cache_runtime.NotifyRecorded(start_tick);
    };
    pipeline = pipeline->Configure(is_indexed, is_indirect_draw);
    if (!pipeline) {
        return;
    }
    image_write_stages |= pipeline->ImageWriteStages();

    UpdateDynamicStates(blocks);

    HandleTransformFeedback(blocks);
    draw_func(pipeline);
    buffer_cache.CopySparseWrites();
    pipeline->EndDraw();

    const uint32_t color_mask = blocks.blend->written_outputs;
    const bool writes_depth =
        blocks.depth_stencil->depth_write != 0 || blocks.depth_stencil->stencil_test != 0;
    texture_cache.MarkRenderTargetsWritten(color_mask, writes_depth);
#ifdef NXEMU_VK_PASS_PROFILE
    scheduler.Passes().Draw(color_mask | (writes_depth ? PassCounters::DEPTH_STENCIL : 0U));
#endif
    if (std::exchange(ScaleTrace::capture_pending, false)) {
        // Keep one matching draw per request. Sampled inputs that alias a render target
        // cannot be read after the draw without confusing them with the output.
        ScaleTrace::capture_fragment = 0;
        const std::string prefix = ScaleTrace::trace_prefix.string() + "-draw-" +
                            std::to_string(ScaleTrace::draw);
        const auto save = [&](VkImageView view, const char* kind, unsigned slot) {
            const ScaleCapture::ColorReadback capture = ScaleCapture::ReadColor(device, memory_allocator, scheduler, view);
            if (capture.pixels.empty()) {
                return;
            }
            const std::string filename = prefix + "-" + kind + "-" + std::to_string(slot) + "-" +
                                  std::to_string(capture.width) + "x" +
                                  std::to_string(capture.height) + ".rgba";
            std::ofstream file(filename, std::ios::binary);
            file.write(reinterpret_cast<const char*>(capture.pixels.data()),
                       static_cast<std::streamsize>(capture.pixels.size()));
        };
        const Framebuffer* framebuffer = texture_cache.GetFramebuffer();
        const std::array<VkImage, 9> images = framebuffer->Images();
        const std::span<const VkImage> targets = std::span{images.data(), framebuffer->NumImages()};
        for (const ScaleTrace::CaptureInput& input : ScaleTrace::capture_inputs) {
            if (std::ranges::find(targets, input.image) == targets.end()) {
                save(input.view, "input", input.slot);
            }
        }
        for (unsigned slot = 0; slot < VideoCommon::IR::TargetsBlock::MaxColors; ++slot) {
            const VideoCommon::ImageViewId id = texture_cache.ColorBufferViewId(slot);
            if (!id || !(color_mask & (1U << slot))) {
                continue;
            }
            const ImageView& view = texture_cache.GetImageView(id);
            if (view.Samples() == VK_SAMPLE_COUNT_1_BIT &&
                !VideoCore::Surface::IsPixelFormatInteger(view.format)) {
                if (const VkImageView handle = view.Handle(Shader::TextureType::Color2D)) {
                    save(handle, "output", slot);
                }
            }
        }
        ScaleTrace::capture_inputs.clear();
    }
}

void RasterizerVulkan::DrawVtgAsCompute(const GraphicsPipeline* pipeline) {
    // The stages running as compute wrote the strips to draw into an index buffer
    const auto [index_buffer, index_offset, index_count]{pipeline->VtgDraw()};
    if (index_count == 0) {
        return;
    }
    const bool dynamic_restart{device.IsExtExtendedDynamicState2Supported()};
    if (dynamic_restart) {
        // The guest state is restored by the next draw
        graphics->dirty.flags[Dirty::PrimitiveRestartEnable] = true;
        graphics->dirty.flags[Dirty::StateEnable] = true;
    }
    scheduler.InvalidateIndexBinding();
    scheduler.Record([pipeline, index_buffer = index_buffer, index_offset = index_offset,
                      index_count = index_count, dynamic_restart,
                      indirect = pipeline->VtgIndirectDraw()](vk::CommandBuffer cmdbuf) {
        if (!pipeline->IsBuilt()) {
            return;
        }
        if (dynamic_restart) {
            cmdbuf.SetPrimitiveRestartEnableEXT(true);
        }
        cmdbuf.BindIndexBuffer(index_buffer, index_offset, VK_INDEX_TYPE_UINT32);
        if (indirect) {
            cmdbuf.DrawIndexedIndirect(indirect->first, indirect->second, 1,
                                       sizeof(VkDrawIndexedIndirectCommand));
        } else {
            cmdbuf.DrawIndexed(index_count, 1, 0, 0, 0);
        }
    });
}

void RasterizerVulkan::TakeBlockChanges() {
    if (graphics->HasChanges()) {
        StateTracker::AddChanges(graphics->dirty, graphics->TakeChanges(),
                                 pipeline_cache.DynamicGroups());
    }
}

void RasterizerVulkan::Draw([[maybe_unused]] bool is_indexed, uint32_t instance_count) {
    vtg_instance_count = instance_count;
    TakeBlockChanges();
    if (VideoCommon::IR::GetMode() == VideoCommon::IR::Mode::Verify) [[unlikely]] {
        VerifyDraw(*graphics, *ir_draw);
    }
    PrepareDraw(DrawArguments::Direct, [this](const GraphicsPipeline* pipeline) {
        if (pipeline->IsVtgAsCompute()) {
            DrawVtgAsCompute(pipeline);
            return;
        }
        DrawParams draw_params{MakeDrawParams(ir_draw->command.args)};
        draw_params.first_index += buffer_cache_runtime.FirstIndexBias();
        if (device.MaxMultiDrawCount() >= 2 && pipeline->CanGroupDraws() &&
            !ir_draw->transform_feedback->enable) {
            if (draw_params.is_indexed) {
                const uint32_t max_batch =
                    std::min(device.MaxMultiDrawCount(), IndexedDrawBatch::MaxBatchCount);
                scheduler.RecordVariableBatch(
                    IndexedDrawBatch{
                        .pipeline = pipeline,
                        .instances = draw_params.num_instances,
                        .first_instance = draw_params.base_instance,
                        .count = 1,
                    },
                    VkMultiDrawIndexedInfoEXT{draw_params.first_index, draw_params.num_vertices,
                                              static_cast<int32_t>(draw_params.base_vertex)},
                    max_batch);
                return;
            }
            const uint32_t max_batch =
                std::min(device.MaxMultiDrawCount(), NonIndexedDrawBatch::MaxBatchCount);
            scheduler.RecordVariableBatch(
                NonIndexedDrawBatch{
                    .pipeline = pipeline,
                    .instances = draw_params.num_instances,
                    .first_instance = draw_params.base_instance,
                    .count = 1,
                },
                VkMultiDrawInfoEXT{draw_params.base_vertex, draw_params.num_vertices}, max_batch);
            return;
        }
        scheduler.Record([pipeline, draw_params](vk::CommandBuffer cmdbuf) {
            if (!pipeline->IsBuilt()) {
                return;
            }
            if (draw_params.is_indexed) {
                cmdbuf.DrawIndexed(draw_params.num_vertices, draw_params.num_instances,
                                   draw_params.first_index, draw_params.base_vertex,
                                   draw_params.base_instance);
            } else {
                cmdbuf.Draw(draw_params.num_vertices, draw_params.num_instances,
                            draw_params.base_vertex, draw_params.base_instance);
            }
        });
    });
}

bool RasterizerVulkan::SupportsNativeIndexedIndirect() const {
    // Without them some stages can run as compute and need the draw parameters on the CPU
    return device.IsGeometryShaderSupported() && device.IsExtTransformFeedbackSupported();
}

bool RasterizerVulkan::DrawIndirect() {
    TakeBlockChanges();
    if (VideoCommon::IR::GetMode() == VideoCommon::IR::Mode::Verify) [[unlikely]] {
        VerifyDraw(*graphics, *ir_draw);
    }
    const VideoCommon::IR::IndirectArgs& params = ir_draw->command.indirect;
    if (params.is_byte_count && !device.IsExtTransformFeedbackSupported()) {
        // The macro draws the vertices counted by the byte count it reads on the CPU
        return false;
    }
    if (!params.is_byte_count && !SupportsNativeIndexedIndirect()) {
        // The stages running as compute need the parameters of the draw on the CPU
        gpu_memory->FlushCaching();
        const GraphicsPipeline* const pipeline{
            pipeline_cache.CurrentGraphicsPipeline(/*is_indirect=*/true)};
        if (pipeline && (pipeline->IsVtgAsCompute() || pipeline->IsTransformFeedbackEmulated())) {
            // A single non-indexed draw keeps its arguments on the GPU when only its vertex and
            // geometry stages run as compute. Draws counted by transform feedback have no
            // arguments to read.
            const bool gpu_arguments = pipeline->CanDrawVtgIndirect() &&
                                       !pipeline->IsTransformFeedbackEmulated() &&
                                       !params.is_byte_count && !params.is_indexed &&
                                       !params.include_count && params.max_draw_counts == 1;
            if (!gpu_arguments) {
                return false;
            }
            vtg_indirect = true;
            vtg_indirect_instance_mask = params.instance_mask;
        }
    }
    // A native draw takes the instance count as written in memory: a masked count is drawn by the
    // macro on the CPU. Only the stages running as compute apply the mask on the GPU.
    if (!vtg_indirect && params.instance_mask != 0xFFFFFFFF) {
        return false;
    }
    buffer_cache.SetDrawIndirect(&params);
    PrepareDraw(DrawArguments::Indirect, [this, &params](const GraphicsPipeline* pipeline) {
        if (pipeline->IsVtgAsCompute()) {
            // Only draws whose stages took their arguments from GPU memory are drawn here. A
            // pipeline that became ready after the arguments were checked has no counts.
            if (pipeline->VtgIndirectDraw()) {
                DrawVtgAsCompute(pipeline);
            }
            return;
        }
        const std::pair<Buffer*, uint32_t> indirect_buffer = buffer_cache.GetDrawIndirectBuffer();
        Buffer* const buffer = indirect_buffer.first;
        const uint32_t offset = indirect_buffer.second;
        if (params.is_byte_count) {
            scheduler.Record([pipeline, buffer_obj = buffer->Handle(), offset,
                              stride = params.stride](vk::CommandBuffer cmdbuf) {
                if (!pipeline->IsBuilt()) {
                    return;
                }
                cmdbuf.DrawIndirectByteCountEXT(1, 0, buffer_obj, offset, 0,
                                                static_cast<uint32_t>(stride));
            });
            return;
        }
        if (params.include_count) {
            const std::pair<Buffer*, uint32_t> count = buffer_cache.GetDrawIndirectCount();
            Buffer* const draw_buffer = count.first;
            const uint32_t offset_base = count.second;
            const bool can_preconvert = device.GetDriverID() == VK_DRIVER_ID_MOLTENVK &&
                !videoSettings.disable_buffer_reorder && params.is_indexed &&
                params.max_draw_counts > 0 && params.max_draw_counts <= (1U << 20) &&
                params.stride >= 20 && params.stride % 4 == 0 && offset % 4 == 0 &&
                params.stride * params.max_draw_counts + device.GetStorageBufferAlignment() <=
                    device.GetMaxStorageBufferRange() &&
                offset_base % 4 == 0 && !scheduler.IsBufferWritten(buffer->Handle()) &&
                !scheduler.IsBufferWritten(draw_buffer->Handle());
            if (can_preconvert) {
                if (!indirect_count_pass) {
                    indirect_count_pass =
                        std::make_unique<IndirectCountPass>(device, scheduler, descriptor_pool);
                }
                const auto [converted, converted_offset] =
                    indirect_scratch.Allocate(params.max_draw_counts * 20);
                indirect_count_pass->Convert(buffer->Handle(), offset, draw_buffer->Handle(),
                                            offset_base, converted, converted_offset,
                                            static_cast<uint32_t>(params.max_draw_counts),
                                            static_cast<uint32_t>(params.stride));
                scheduler.Record([pipeline, converted, converted_offset,
                                  draws = static_cast<uint32_t>(params.max_draw_counts)](
                                     vk::CommandBuffer cmdbuf) {
                    if (pipeline->IsBuilt()) {
                        cmdbuf.DrawIndexedIndirect(converted, converted_offset, draws, 20);
                    }
                });
                return;
            }
            scheduler.Record([pipeline, draw_buffer_obj = draw_buffer->Handle(),
                              buffer_obj = buffer->Handle(), offset_base, offset,
                              params](vk::CommandBuffer cmdbuf) {
                if (!pipeline->IsBuilt()) {
                    return;
                }
                if (params.is_indexed) {
                    cmdbuf.DrawIndexedIndirectCount(
                        buffer_obj, offset, draw_buffer_obj, offset_base,
                        static_cast<uint32_t>(params.max_draw_counts), static_cast<uint32_t>(params.stride));
                } else {
                    cmdbuf.DrawIndirectCount(buffer_obj, offset, draw_buffer_obj, offset_base,
                                             static_cast<uint32_t>(params.max_draw_counts),
                                             static_cast<uint32_t>(params.stride));
                }
            });
            return;
        }
        scheduler.Record([pipeline, buffer_obj = buffer->Handle(), offset,
                          params](vk::CommandBuffer cmdbuf) {
            if (!pipeline->IsBuilt()) {
                return;
            }
            if (params.is_indexed) {
                cmdbuf.DrawIndexedIndirect(buffer_obj, offset,
                                           static_cast<uint32_t>(params.max_draw_counts),
                                           static_cast<uint32_t>(params.stride));
            } else {
                cmdbuf.DrawIndirect(buffer_obj, offset, static_cast<uint32_t>(params.max_draw_counts),
                                    static_cast<uint32_t>(params.stride));
            }
        });
    });
    buffer_cache.SetDrawIndirect(nullptr);
    vtg_indirect = false;
    return true;
}

void RasterizerVulkan::DrawTexture(const VideoCommon::IR::DrawTextureCommand& draw_texture_state) {
    TakeBlockChanges();
    SCOPE_EXIT {
        gpu.TickWork();
    };
    FlushWork(ir_draw);

    query_cache.NotifySegment(true);

    std::scoped_lock l{texture_cache.mutex};
    texture_cache.SynchronizeGraphicsDescriptors();
    texture_cache.UpdateRenderTargets(false);

    UpdateDynamicStates(*ir_draw);

    query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64,
                              ir_draw->raster->count_samples != 0);
    Sampler* const sampler = texture_cache.GetGraphicsSampler(draw_texture_state.src_sampler);
    const ImageView& texture = texture_cache.GetImageView(draw_texture_state.src_texture);
    const Framebuffer* framebuffer = texture_cache.GetFramebuffer();

    const bool src_rescaling = texture_cache.IsRescaling() && texture.IsRescaled();
    const bool dst_rescaling = texture_cache.IsRescaling() && framebuffer->IsRescaled();

    const VideoCommon::DrawTextureRegions regions{draw_texture_state, dst_rescaling, src_rescaling};
    Extent3D src_size = texture.size;
    if (src_rescaling) {
        src_size.width = videoSettings.resolution_info.ScaleUp(src_size.width);
        src_size.height = videoSettings.resolution_info.ScaleUp(src_size.height);
    }
    // DrawTexture follows the same scissor selection and scaling as a regular draw.
    const VideoCommon::IR::ViewportsBlock& viewports = *ir_draw->viewports;
    const uint32_t up_scale = dst_rescaling ? videoSettings.resolution_info.up_scale : 1U;
    const uint32_t down_shift = dst_rescaling ? videoSettings.resolution_info.down_shift : 0U;
    const VideoCommon::IR::DrawTextureState state = VideoCommon::IR::StateOfDrawTexture(*ir_draw);
    if (state.blend.write_mask == 0) {
        return;
    }
    std::optional<VkRect2D> scissor;
    if (viewports.whole_render_area != 0) {
        scissor = RenderAreaScissor(viewports, up_scale, down_shift);
    } else if ((viewports.scissor_mask & 1) != 0) {
        const VideoCommon::IR::ViewportsBlock::Scissor& src = viewports.scissors[0];
        // Reject empty or reversed bounds before GetScissorState converts the extent to uint32_t.
        if (src.max_x <= src.min_x || src.max_y <= src.min_y) {
            scissor = VkRect2D{};
        } else {
            scissor = GetScissorState(viewports, 0, up_scale, down_shift);
        }
    }
    blit_image.BlitColor(framebuffer, texture.RenderTarget(), texture.ImageHandle(),
                         sampler->Handle(), regions.dst, regions.src, src_size, scissor,
                         state);
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        texture_cache.RecordDrawTextureAccesses(scheduler.CurrentTick(), texture);
    }
    texture_cache.MarkRenderTargetsWritten(~0U, false);
}

void RasterizerVulkan::Clear(const VideoCommon::IR::ClearCommand& command) {
    TakeBlockChanges();
    FlushWork(ir_draw);
    gpu_memory->FlushCaching();

    query_cache.NotifySegment(true);
    query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64,
                              ir_draw->raster->count_samples != 0);

    const uint32_t layer_count = command.layer_count;
    const bool use_color = command.color_mask != 0;
    const bool use_depth = command.depth;
    const bool use_stencil = command.stencil;
    if (!use_color && !use_depth && !use_stencil) {
        return;
    }

    std::scoped_lock lock{texture_cache.mutex};
    // After the clear has opened its render pass
    SCOPE_EXIT {
        texture_cache.MarkRenderTargetsWritten(~0U, true);
    };
    texture_cache.UpdateRenderTargets(true, &command);
    const Framebuffer* framebuffer = texture_cache.GetFramebuffer();
    const VkExtent2D render_area = framebuffer->RenderArea();
    const uint32_t color_write_mask = use_color ? (1U << command.target) : 0;
    const uint32_t color_scratch_mask = framebuffer->ColorScratchMask(color_write_mask);
    uint32_t up_scale = 1;
    uint32_t down_shift = 0;
    if (texture_cache.IsRescaling()) {
        up_scale = videoSettings.resolution_info.up_scale;
        down_shift = videoSettings.resolution_info.down_shift;
    }
    UpdateViewportsState(*ir_draw);

    VkRect2D default_scissor;
    default_scissor.offset.x = 0;
    default_scissor.offset.y = 0;
    default_scissor.extent.width = std::numeric_limits<int32_t>::max();
    default_scissor.extent.height = std::numeric_limits<int32_t>::max();

    VkClearRect clear_rect{
        .rect = command.use_scissor
                    ? GetScissorState(*ir_draw->viewports, 0, up_scale, down_shift)
                    : default_scissor,
        .baseArrayLayer = command.layer,
        .layerCount = layer_count,
    };
    if (clear_rect.rect.extent.width == 0 || clear_rect.rect.extent.height == 0) {
        return;
    }
    clear_rect.rect.extent = VkExtent2D{
        .width = std::min(clear_rect.rect.extent.width, render_area.width),
        .height = std::min(clear_rect.rect.extent.height, render_area.height),
    };
    if (coherence_manager.DependenciesEnabled() && clear_rect.rect.extent.width &&
        clear_rect.rect.extent.height && layer_count) [[unlikely]] {
        texture_cache.RecordClearAccesses(scheduler.CurrentTick(), command);
    }

    const bool clears_whole_pass =
        clear_rect.rect.offset.x == 0 && clear_rect.rect.offset.y == 0 &&
        clear_rect.rect.extent.width == render_area.width &&
        clear_rect.rect.extent.height == render_area.height && clear_rect.baseArrayLayer == 0 &&
        clear_rect.layerCount >= framebuffer->Layers();

    const uint32_t color_attachment = command.target;
    if (use_color && framebuffer->HasAspectColorBit(color_attachment)) {
        const VideoCore::Surface::PixelFormat format =
            ir_draw->targets->output_formats[color_attachment];
        bool is_integer = IsPixelFormatInteger(format);
        bool is_signed = IsPixelFormatSignedInteger(format);
        size_t int_size = PixelComponentSizeBitsInteger(format);
        VkClearValue clear_value{};
        if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK || !is_integer) {
            // Clear registers contain raw float/int/uint bits selected by the target format.
            // Copying the words also preserves integer values whose float view is a NaN.
            std::memcpy(clear_value.color.float32, command.color.data(),
                        command.color.size() * sizeof(float));
        } else {
            // For an integer target the clear registers hold the integer's bits: each channel
            // keeps its low bits, sign-extended for a signed format
            for (size_t i = 0; i < 4; i++) {
                size_t bits = int_size == 0 ? 32 : int_size;
                if (format == VideoCore::Surface::PixelFormat::A2B10G10R10_UINT && i == 3) {
                    bits = 2;
                }
                const uint32_t raw = std::bit_cast<uint32_t>(command.color[i]);
                const uint32_t mask = bits >= 32 ? ~uint32_t{0} : (uint32_t{1} << bits) - 1;
                if (!is_signed) {
                    clear_value.color.uint32[i] = raw & mask;
                } else {
                    const uint32_t sign = bits >= 32 ? 0 : uint32_t{1} << (bits - 1);
                    clear_value.color.int32[i] = static_cast<int32_t>(((raw & mask) ^ sign) - sign);
                }
            }
        }

        // MoltenVK's native attachment clears can round large 32-bit integers.
        // The typed shader clear preserves their exact values, including full clears.
        const bool integer_shader_clear =
            device.GetDriverID() == VK_DRIVER_ID_MOLTENVK && is_integer;
        if (command.color_mask == 0xf && !integer_shader_clear) {
            texture_cache.MarkColorTargetCleared(color_attachment);
            if (!clears_whole_pass ||
                !scheduler.RequestClearingRenderpass(framebuffer, 1U << color_attachment,
                                                     color_attachment, clear_value)) {
                scheduler.RequestRenderpass(framebuffer, color_scratch_mask);
                scheduler.Record([color_attachment, clear_value,
                                  clear_rect](vk::CommandBuffer cmdbuf) {
                    const VkClearAttachment attachment{
                        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                        .colorAttachment = color_attachment,
                        .clearValue = clear_value,
                    };
                    cmdbuf.ClearAttachments(attachment, clear_rect);
                });
            }
        } else {
            const uint8_t color_mask = static_cast<uint8_t>(command.color_mask);
            const Region2D dst_region = ToRegion(clear_rect.rect);
            if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
                for (uint32_t layer = 0; layer < clear_rect.layerCount; ++layer) {
                    const Framebuffer* clear_framebuffer = texture_cache.GetClearFramebuffer(
                        color_attachment, clear_rect.baseArrayLayer + layer);
                    blit_image.ClearColor(clear_framebuffer, color_mask, clear_value.color, format,
                                          dst_region);
                }
                // The framebuffer slot storage can grow while creating the helper framebuffer.
                framebuffer = texture_cache.GetFramebuffer();
            } else {
                blit_image.ClearColor(framebuffer, color_mask, command.color, dst_region);
            }
        }
    }

    if (!use_depth && !use_stencil) {
        return;
    }
    VkImageAspectFlags aspect_flags = 0;
    if (use_depth && framebuffer->HasAspectDepthBit()) {
        aspect_flags |= VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    if (use_stencil && framebuffer->HasAspectStencilBit()) {
        aspect_flags |= VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    if (aspect_flags == 0) {
        return;
    }

    if (use_stencil && framebuffer->HasAspectStencilBit() && command.stencil_mask != 0xFF) {
        const uint32_t compare_mask = ir_draw->depth_stencil->front.compare_mask;
        const Region2D dst_region = ToRegion(clear_rect.rect);
        if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
            for (uint32_t layer = 0; layer < clear_rect.layerCount; ++layer) {
                const Framebuffer* clear_framebuffer = texture_cache.GetClearFramebuffer(
                    VideoCommon::IR::TargetsBlock::MaxColors, clear_rect.baseArrayLayer + layer);
                blit_image.ClearDepthStencil(clear_framebuffer, use_depth, command.depth_value,
                                             command.stencil_mask, command.stencil_value,
                                             compare_mask, dst_region);
            }
        } else {
            blit_image.ClearDepthStencil(framebuffer, use_depth, command.depth_value,
                                         command.stencil_mask, command.stencil_value, compare_mask,
                                         dst_region);
        }
    } else {
        VkClearValue clear_value{};
        clear_value.depthStencil.depth = command.depth_value;
        clear_value.depthStencil.stencil = command.stencil_value;
        uint32_t clear_bits = 0;
        if ((aspect_flags & VK_IMAGE_ASPECT_DEPTH_BIT) != 0) {
            clear_bits |= RenderPassKey::CLEAR_DEPTH;
        }
        if ((aspect_flags & VK_IMAGE_ASPECT_STENCIL_BIT) != 0) {
            clear_bits |= RenderPassKey::CLEAR_STENCIL;
        }
        if (clears_whole_pass &&
            scheduler.RequestClearingRenderpass(framebuffer, clear_bits, VideoCommon::IR::TargetsBlock::MaxColors,
                                                clear_value)) {
            return;
        }
        // A masked color clear may have selected a color-only helper framebuffer.
        scheduler.RequestRenderpass(framebuffer, color_scratch_mask);
        scheduler.Record([clear_depth = command.depth_value, clear_stencil = command.stencil_value,
                          clear_rect, aspect_flags](vk::CommandBuffer cmdbuf) {
            VkClearAttachment attachment;
            attachment.aspectMask = aspect_flags;
            attachment.colorAttachment = 0;
            attachment.clearValue.depthStencil.depth = clear_depth;
            attachment.clearValue.depthStencil.stencil = clear_stencil;
            cmdbuf.ClearAttachments(attachment, clear_rect);
        });
    }
}

void RasterizerVulkan::DispatchCompute(const VideoCommon::IR::ComputeCommand& command) {
    FlushWork(nullptr);
    gpu_memory->FlushCaching();

    ComputePipeline* pipeline{pipeline_cache.CurrentComputePipeline(command)};
    if (!pipeline) {
        return;
    }
    if (!pipeline->IsBuilt()) {
        // Flush prior GPU work before recording the wait command on VulkanWorker so
        // earlier draws, queries, readbacks, and fences are not trapped behind compilation.
        ReleaseDrawLocks();
        scheduler.Flush();
    }
    Common::ScopedLockBoth lock{texture_cache.mutex, buffer_cache.mutex};
    const auto end_render_pass = [this] {
        if (scheduler.IsInsideRenderPass()) {
            scheduler.RequestOutsideRenderPassOperationContext(IdleBarrierStages());
            scheduler.MarkExecutionIdle();
        }
    };
    // Before the uploads of Configure, which would end the pass without waiting for all its stages
    end_render_pass();
    VideoCommon::Coherence::ScopedDependencyCommand dep_cmd;
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        dep_cmd.Begin(&coherence_manager.Dependencies(),
                      VideoCommon::Coherence::CommandDescriptor{
                          .kind = command.indirect_address
                                      ? VideoCommon::Coherence::CommandClass::ComputeIndirect
                                      : VideoCommon::Coherence::CommandClass::Compute,
                          .tick = scheduler.CurrentTick(),
                          .mapping_gen = coherence_manager.MappingGeneration(),
                          .gpu_mapping_gen = gpu_memory ? gpu_memory->MappingGeneration() : 0,
                      });
    }
    ComputeDispatchAccesses& dispatch_accesses = compute_accesses;
    const uint64_t start_tick = scheduler.CurrentTick();
    SCOPE_EXIT {
        buffer_cache_runtime.NotifyRecorded(start_tick);
    };
    pipeline = pipeline->Configure(command, *gpu_memory, scheduler, buffer_cache, texture_cache,
                                   dispatch_accesses);
    if (!pipeline) {
        return;
    }
    // Converting or rescaling an image draws it, which leaves a render pass open
    end_render_pass();
    // Compute write visibility is published lazily by Scheduler::PendingCompute() on the first
    // conflicting dispatch, render pass, transfer, explicit barrier, or submission boundary.
    SCOPE_EXIT {
        buffer_cache.CopySparseWrites();
    };

    const auto update_images_written_by_buffers = [this] {
        buffer_cache.ForEachWrittenComputeStorageBuffer(
            [this](auto& buffer, uint32_t offset, DAddr address, uint32_t size) {
                texture_cache.UpdateImagesFromBuffer(address, size, buffer.Handle(), offset);
            });
    };

    if (command.indirect_address) {
        constexpr uint32_t argument_bytes = VideoCommon::IR::ComputeCommand::ArgumentBytes;
        static constexpr VideoCommon::ObtainBufferSynchronize sync_info = VideoCommon::ObtainBufferSynchronize::FullSynchronize;
        // The parameters are only read, what the GPU wrote there still has to reach the guest
        const VideoCommon::ObtainBufferOperation post_op = VideoCommon::ObtainBufferOperation::DoNothing;
        const std::pair<Buffer*, uint32_t> indirect_pair =
            buffer_cache.ObtainBuffer(*command.indirect_address, argument_bytes, sync_info, post_op);
        Buffer* const buffer = indirect_pair.first;
        const uint32_t offset = indirect_pair.second;
        // The dispatch reads its parameters later in this command buffer. An upload reordered
        // before it would replace parameters an earlier shader wrote.
        buffer->MarkUsage(offset, argument_bytes);
        dispatch_accesses.PushBuffer(buffer->Handle(), offset, argument_bytes,
                                     buffer->CpuAddr() + offset, argument_bytes, false);
        if (scheduler.PendingCompute().ConflictsWithDispatch(
                dispatch_accesses.Buffers(), dispatch_accesses.Images(),
                dispatch_accesses.untracked, dispatch_accesses.dynamic_image_reads)) {
            scheduler.FlushPendingComputeBarrier();
        }
        const bool was_idle = scheduler.IsExecutionIdle();
        scheduler.Record([pipeline, indirect_buffer = buffer->Handle(),
                          indirect_offset = offset](vk::CommandBuffer cmdbuf) {
            if (pipeline->HasBuildFailed()) {
                return;
            }
            cmdbuf.DispatchIndirect(indirect_buffer, indirect_offset);
        });
        scheduler.RecordPendingComputeDispatch(
            was_idle, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, dispatch_accesses.Buffers(),
            dispatch_accesses.Images(), dispatch_accesses.untracked,
            dispatch_accesses.has_image_writes, dispatch_accesses.dynamic_image_reads);
        pipeline->FinishRuntimeImageWrites(scheduler, texture_cache);
        update_images_written_by_buffers();
        return;
    }
    if (scheduler.PendingCompute().ConflictsWithDispatch(
            dispatch_accesses.Buffers(), dispatch_accesses.Images(), dispatch_accesses.untracked,
            dispatch_accesses.dynamic_image_reads)) {
        scheduler.FlushPendingComputeBarrier();
    }
    const bool was_idle = scheduler.IsExecutionIdle();
    scheduler.Record([pipeline, dim = command.grid](vk::CommandBuffer cmdbuf) {
        if (pipeline->HasBuildFailed()) {
            return;
        }
        cmdbuf.Dispatch(dim[0], dim[1], dim[2]);
    });
    scheduler.RecordPendingComputeDispatch(was_idle, 0U, dispatch_accesses.Buffers(),
                                           dispatch_accesses.Images(), dispatch_accesses.untracked,
                                           dispatch_accesses.has_image_writes,
                                           dispatch_accesses.dynamic_image_reads);
    pipeline->FinishRuntimeImageWrites(scheduler, texture_cache);
    update_images_written_by_buffers();
}

void RasterizerVulkan::ResetCounter(VideoCommon::QueryType type) {
    if (type != VideoCommon::QueryType::ZPassPixelCount64) {
        LOG_DEBUG(Render_Vulkan, "Unimplemented counter reset={}", type);
        return;
    }
    query_cache.CounterReset(type);
}

void RasterizerVulkan::Query(const VideoCommon::IR::QueryCommand& command) {
    const auto& [gpu_addr, type, flags, payload, subreport] = command;
    query_cache.CounterReport(gpu_addr, type, flags, payload, subreport,
                              coherence_manager.DependenciesEnabled() ? scheduler.CurrentTick() : 0);
}

std::optional<uint32_t> RasterizerVulkan::PendingSemaphoreValue(GPUVAddr addr) {
    return query_cache.PendingPayload(addr);
}

bool RasterizerVulkan::HasPendingResult(DAddr addr, uint64_t size) {
    return query_cache.AwaitsProtectedResult(addr, size) && query_cache.HasPendingResult(addr, size);
}

void RasterizerVulkan::GpuWrittenResults(DAddr addr, uint64_t size,
                                         std::vector<std::pair<DAddr, uint64_t>>& ranges) {
    // Only results kept unreadable by the CPU can be pending once the guest moved on
    if (!query_cache.AwaitsProtectedResult(addr, size)) {
        return;
    }
    query_cache.HostSyncedResults(addr, size, ranges);
}

void RasterizerVulkan::WaitInPlaceReads(DAddr addr, uint64_t size) {
    // Kept descriptors read a buffer in place again without binding it, in later ticks than its
    // hold: wait for all the work recorded so far, once for the range
    bool waited = false;
    uint64_t waited_tick{};
    buffer_cache.WaitInPlaceReads(addr, size, [&](uint64_t hold_tick) {
        if (waited && hold_tick <= waited_tick) {
            return;
        }
        waited = true;
        waited_tick = scheduler.CurrentTick();
        WaitInPlaceTick(waited_tick);
    });
}

void RasterizerVulkan::WaitInPlaceTick(uint64_t tick) {
    if (scheduler.IsFree(tick)) {
        return;
    }
    if (tick >= scheduler.CurrentTick()) {
        // Still recorded: only the thread that records may submit it
        switch (VideoCore::gpu_thread_role) {
        case VideoCore::GpuThreadRole::Draw:
            scheduler.Flush();
            break;
        case VideoCore::GpuThreadRole::Decode: {
            const Tegra::ExecutionLock lock = gpu.LockExecution();
            if (tick >= scheduler.CurrentTick()) {
                scheduler.Flush();
            }
            break;
        }
        case VideoCore::GpuThreadRole::None:
            if (!RequestInPlaceSubmit(tick)) {
                return;
            }
            break;
        }
    }
    scheduler.GetMasterSemaphore().Wait(tick);
}

bool RasterizerVulkan::RequestInPlaceSubmit(uint64_t tick) {
    Common::LockOrder::Wait(this, Common::LockOrder::GpuExecution);
    std::unique_lock lock{in_place_wait_mutex};
    if (in_place_waits_stopped) {
        return false;
    }
    in_place_submit_tick = std::max(in_place_submit_tick, tick);
    in_place_submit_requested.store(true, std::memory_order_release);
    gpu.WakeGpuThread();
    in_place_wait_cv.wait(lock, [this, tick] {
        return in_place_waits_stopped || tick < scheduler.CurrentTick();
    });
    return !in_place_waits_stopped;
}

void RasterizerVulkan::ServiceInPlaceWaits() {
    // A puller method can run on the decode thread, which doesn't record
    if (VideoCore::gpu_thread_role != VideoCore::GpuThreadRole::Draw) {
        return;
    }
    if (!in_place_submit_requested.load(std::memory_order_acquire)) [[likely]] {
        return;
    }
    uint64_t tick;
    {
        std::scoped_lock lock{in_place_wait_mutex};
        in_place_submit_requested.store(false, std::memory_order_relaxed);
        tick = std::exchange(in_place_submit_tick, 0);
    }
    if (tick >= scheduler.CurrentTick()) {
        scheduler.Flush();
    }
    {
        // The waiters test the tick under the lock, so none misses the notification
        std::scoped_lock lock{in_place_wait_mutex};
    }
    in_place_wait_cv.notify_all();
}

void RasterizerVulkan::StopInPlaceWaits() {
    {
        std::scoped_lock lock{in_place_wait_mutex};
        in_place_waits_stopped = true;
    }
    in_place_wait_cv.notify_all();
}

bool RasterizerVulkan::IsCachedOnlyForQueryResults(DAddr addr, uint64_t size) const {
    // A page held for results holds one cached count, added before its bit is set and
    // removed after it is cleared
    const DAddr end = addr + size;
    for (DAddr page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
         page += Core::DEVICE_PAGESIZE) {
        if (!query_cache.HoldsResultPage(page) ||
            !device_memory.IsCachedOnce(page, Core::DEVICE_PAGESIZE)) {
            return false;
        }
    }
    return true;
}

void RasterizerVulkan::SignalReference() {
    fence_manager.SignalReference();
}

bool RasterizerVulkan::OthersWaitForDrawLocks() const noexcept {
    return buffer_cache.mutex.HasWaiters() || texture_cache.mutex.HasWaiters();
}

void RasterizerVulkan::ReleaseDrawLocks() {
    if (!std::exchange(draw_locks_kept, false)) {
        return;
    }
    draws_under_locks = 0;
    texture_cache.mutex.unlock();
    buffer_cache.mutex.unlock();
}

void RasterizerVulkan::WaitForIdle() {
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        coherence_manager.Dependencies().RecordBarrier(scheduler.CurrentTick());
    }
    query_cache.NotifyWFI();

    // Ending a render pass publishes its attachments, and copies and uploads publish what they
    // write. Deferred compute bursts, graphics shader storage, and transform-feedback writes still
    // need a memory barrier; otherwise an execution barrier orders earlier reads before later
    // writes, folded into EndRenderPass when a render pass is active.
    const bool had_pending_compute = scheduler.HasPendingComputeBarrier();
    if (had_pending_compute && !has_storage_writes &&
        scheduler.PendingCompute().WasExecutionIdle()) {
        scheduler.FlushPendingComputeBarrier();
        scheduler.MarkExecutionIdle();
        fence_manager.SignalOrdering();
        return;
    }
    if (has_storage_writes || had_pending_compute) {
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        // The idle stages include those of the pending dispatches
        scheduler.ClearPendingComputeBarrier();
        if (scheduler.RequestOutsideRenderPassOperationContext(IdleBarrierStages(),
                                                               &WRITE_BARRIER)) {
            has_storage_writes = false;
            image_write_stages = 0;
        } else {
            IdleBarrier(true);
        }
        scheduler.MarkExecutionIdle();
    } else if (KeepPassAtBarrier()) {
        // Nothing to order before the pass ends
    } else if (scheduler.RequestOutsideRenderPassOperationContext(IdleBarrierStages())) {
        scheduler.MarkExecutionIdle();
    } else if (!scheduler.IsExecutionIdle()) {
        IdleBarrier(false);
        scheduler.MarkExecutionIdle();
    }
    fence_manager.SignalOrdering();
}

bool RasterizerVulkan::KeepPassAtBarrier() {
    // Most draws after a barrier read none of the targets, and ending the pass stores and loads
    // all of them on a tile GPU.
    if (!scheduler.IsInsideRenderPass() || has_storage_writes || image_write_stages != 0 ||
        !texture_cache.DeferReadBarrier()) {
        return false;
    }
    scheduler.WaitAtPassEnd(IdleBarrierStages());
    return true;
}

VkPipelineStageFlags RasterizerVulkan::IdleBarrierStages() const noexcept {
    // Everything but wait pixel operations. This intentionally includes FRAGMENT_SHADER_BIT because
    // fragment shaders can still read textures or write storage buffers.
    VkPipelineStageFlags flags =
        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    // Naming these stages needs their device features. Without them no shader runs there.
    if (device.IsTessellationShaderSupported()) {
        flags |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
                 VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
    }
    if (device.IsGeometryShaderSupported()) {
        flags |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
    }
    if (device.IsExtTransformFeedbackSupported()) {
        flags |= VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT;
    }
    return flags;
}

void RasterizerVulkan::IdleBarrier(bool publish_writes) {
    has_storage_writes = false;
    if (publish_writes) {
        image_write_stages = 0;
    }
    const VkPipelineStageFlags flags = IdleBarrierStages();

    scheduler.Record([flags, publish_writes](vk::CommandBuffer cmdbuf) {
        if (!publish_writes) {
            cmdbuf.PipelineBarrier(flags, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
            return;
        }
        // WFI must publish prior writes, not just order execution. In particular, compute or
        // storage output may become a vertex buffer or an indirect draw argument after this point.
        static constexpr VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(flags, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
    });
}

void RasterizerVulkan::FragmentBarrier() {
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        coherence_manager.Dependencies().RecordBarrier(scheduler.CurrentTick());
    }
    static constexpr VkMemoryBarrier WRITE_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    static constexpr VkMemoryBarrier IMAGE_WRITE_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };

    // Ending the render pass already makes color/depth attachment writes visible.
    // Fold IdleBarrierStages and any pending shader/storage write visibility into the post-pass
    // barrier so an immediately following WaitForIdle / invalidate_texture_data_cache does not
    // emit a second full-pipeline barrier.
    // The idle stages include every shader stage that can have written an image.
    if (KeepPassAtBarrier()) {
        return;
    }
    if (scheduler.IsInsideRenderPass()) {
        const VkMemoryBarrier* const extra_barrier =
            has_storage_writes ? &WRITE_BARRIER
                               : (image_write_stages != 0 ? &IMAGE_WRITE_BARRIER : nullptr);
        scheduler.RequestOutsideRenderPassOperationContext(IdleBarrierStages(), extra_barrier);
        has_storage_writes = false;
        image_write_stages = 0;
        scheduler.MarkExecutionIdle();
        return;
    }

    if (scheduler.HasPendingComputeBarrier() && scheduler.PendingCompute().HasImageWrites()) {
        scheduler.FlushPendingComputeBarrier();
    }

    if (image_write_stages == 0) {
        return;
    }

    // Naming the tessellation and geometry stages needs their device features, so use the
    // generic graphics stage for the readers.
    static constexpr VkPipelineStageFlags SHADER_STAGES =
        VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;

    const VkPipelineStageFlags src_stages = image_write_stages;
    image_write_stages = 0;
    scheduler.Record([src_stages](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(src_stages, SHADER_STAGES, 0, IMAGE_WRITE_BARRIER);
    });
}

void RasterizerVulkan::TiledCacheBarrier() {
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        coherence_manager.Dependencies().RecordBarrier(scheduler.CurrentTick());
    }
    // EndRenderPass publishes previous attachment writes before subsequent guest reads.
    if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK && !KeepPassAtBarrier()) {
        scheduler.RequestOutsideRenderPassOperationContext();
    }
    // As in Ryubing, apply the texture barrier when shaders wrote to images. Ending the render
    // pass on every call would split render passes for no reason on other drivers.
    if (image_write_stages != 0) {
        FragmentBarrier();
    }
}

void RasterizerVulkan::OnCpuWriteOutsideBuffers(DAddr addr, uint64_t size) {
    if (coherence_mode == VideoCommon::Coherence::ManagerMode::Verify) [[unlikely]] {
        (void)coherence_manager.CheckDeviceCpuWrite(device_memory, addr, size, false, false, true);
    }
}

void RasterizerVulkan::OnChannelBound(Tegra::Control::ChannelState& channel) {
    query_cache.BindToChannel(channel.bind_id);
    state_tracker.ChangeChannel(channel.Graphics());
    state_tracker.InvalidateState();
}

void RasterizerVulkan::OnFrameEnd() {
#ifdef NXEMU_VK_PASS_PROFILE
    static const bool profile_passes = std::getenv("NXEMU_VK_PASS_CSV") != nullptr;
    if (profile_passes) {
        scheduler.Record([](vk::CommandBuffer) { GpuTimer::NextFrame(); });
    }
    if (const std::string counters = scheduler.Passes().Frame(); !counters.empty()) {
        LOG_INFO(Render_Vulkan, "{}", counters);
    }
#endif
    if (coherence_mode != VideoCommon::Coherence::ManagerMode::Off) [[unlikely]] {
        coherence_manager.OnFrame();
    }
    pipeline_cache.RecordDiagnosticFrame();
    draw_counter = 0;
}

void RasterizerVulkan::FlushCommands() {
    if (draw_counter == 0) {
        return;
    }
    draw_counter = 0;
    // InnerFence::Queue() already flushed the current submission before SignalFence
    // calls FlushCommands(); skip submitting a second empty command buffer.
    if (!scheduler.HasRecordedWork()) {
        return;
    }
    scheduler.Flush();
}

bool RasterizerVulkan::AccelerateConditionalRendering() {
    if (coherence_manager.DependenciesEnabled() && graphics && gpu_memory) [[unlikely]] {
        RecordPredicateAccess(graphics->predicate);
    }
    gpu_memory->FlushCaching();
    if (scheduler.HasPendingComputeBarrier()) [[unlikely]] {
        scheduler.FlushPendingComputeBarrier();
    }
    if (query_cache.AccelerateHostConditionalRendering()) {
        return true;
    }
    // Let the guest render condition resolve through the normal fallback when
    // the host cannot execute it directly.
    return false;
}

bool RasterizerVulkan::TryFlushQueryResults(DAddr addr, uint64_t size) {
    return query_cache.TryWriteResults(addr, size);
}

std::optional<FramebufferTextureInfo> RasterizerVulkan::AccelerateDisplay(
    const Tegra::FramebufferConfig& config, DAddr framebuffer_addr, uint32_t pixel_stride) {
    if (!framebuffer_addr) {
        return {};
    }
    std::scoped_lock lock{texture_cache.mutex};
    const auto [image_view, scaled] =
        texture_cache.TryFindFramebufferImageView(config, framebuffer_addr);
    if (!image_view) {
        return {};
    }
    if (scheduler.HasPendingComputeBarrier() &&
        scheduler.PendingCompute().ConflictsWithImage(image_view->ImageHandle(),
                                                      image_view->image_id.index, false)) [[unlikely]] {
        scheduler.FlushPendingComputeBarrier();
    }
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        texture_cache.RecordPresentAccess(scheduler.CurrentTick(), *image_view);
    }
    query_cache.NotifySegment(false);

    const Settings::ResolutionScalingInfo& resolution = videoSettings.resolution_info;

    FramebufferTextureInfo info{};
    info.image = image_view->ImageHandle();
    if (ScaleTrace::Active()) ScaleTrace::output << "PRESENT " << info.image << '\n';
    info.image_view = image_view->Handle(Shader::TextureType::Color2D);
    info.width = image_view->size.width;
    info.height = image_view->size.height;
    info.scaled_width = scaled ? resolution.ScaleUp(info.width) : info.width;
    info.scaled_height = scaled ? resolution.ScaleUp(info.height) : info.height;
    return info;
}

void RasterizerVulkan::FlushWork(const VideoCommon::IR::DrawBlocks* draw) {
#if defined(ANDROID) || defined(__ANDROID__)
    static constexpr uint32_t DRAWS_TO_DISPATCH = 1024;
#else
    static constexpr uint32_t DRAWS_TO_DISPATCH = 4096;
#endif // ANDROID

    static constexpr uint32_t DRAWS_TO_SUBMIT_BETWEEN_PASSES = 64;

    // Tile-based GPUs process a pass's geometry before its pixels, so long passes that are
    // cheap to split (shadow maps and other small targets) are submitted in pieces.
    static constexpr uint32_t DRAWS_TO_SUBMIT_CHEAP_PASS = 128;
    static constexpr uint64_t CHEAP_PASS_MAX_SPLIT_COST = 300'000;

    // Keep successive IR passes in one submission while work is already queued.
    // A changed target block is only a scheduling hint. Guest ordering, memory
    // barriers and explicit submissions are independent of this decision.
    constexpr size_t targets = static_cast<size_t>(VideoCommon::IR::BlockKind::Targets);
    const VideoCommon::IR::BlockId next = draw ? draw->command.blocks[targets] : 0;
    const bool boundary = next != std::exchange(previous_targets, next);
    if (boundary && draw_counter >= DRAWS_TO_SUBMIT_BETWEEN_PASSES) {
        const uint64_t tick = scheduler.CurrentTick();
        // Leave one submission queued ahead of the GPU. Completed ticks can be
        // stale, so bound the delay even when the completion cache lags.
        constexpr uint32_t max_batch = 4 * DRAWS_TO_SUBMIT_BETWEEN_PASSES;
        if (tick <= 2 || scheduler.IsFree(tick - 2) || draw_counter >= max_batch ||
            device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
            if (scheduler.HasRecordedWork()) {
                scheduler.Flush();
            }
            draw_counter = 0;
        }
    }
    // Nothing of this draw is recorded yet, so every handed out staging buffer is in use by
    // recorded commands only.
    if (staging_pool.IsOverBudget()) {
        // The pool may wait for the GPU, and other threads must not wait for the locks meanwhile.
        ReleaseDrawLocks();
        staging_pool.SubmitAndRelease();
        draw_counter = 0;
    }

    // Only check multiples of 8 draws
    static_assert(DRAWS_TO_DISPATCH % 8 == 0);
    if ((++draw_counter & 7) != 7) {
        return;
    }
    if (draw_counter >= DRAWS_TO_SUBMIT_CHEAP_PASS && draw_counter < DRAWS_TO_DISPATCH &&
        device.GetDriverID() == VK_DRIVER_ID_MOLTENVK &&
        scheduler.RenderPassSplitCost() <= CHEAP_PASS_MAX_SPLIT_COST) {
        scheduler.Flush();
        draw_counter = 0;
        return;
    }
    if (draw_counter < DRAWS_TO_DISPATCH) {
        // Batch opportunistic worker handoffs once at least half a 32 KiB CommandPage has
        // accumulated. Explicit guest flushes/waits, natural page overflows, and the periodic
        // driver submission below retain their original cadence.
        if ((draw_counter & 31) == 31) {
            static constexpr size_t OpportunisticChunkMinBytes = 16384;
            scheduler.DispatchWorkIfChunkFilled(OpportunisticChunkMinBytes);
        }
        return;
    }
    // Otherwise (every certain number of draws) flush execution.
    // This submits commands to the Vulkan driver.
    if (scheduler.HasRecordedWork()) {
        scheduler.Flush();
    }
    draw_counter = 0;
}

bool AccelerateDMA::AcceptsImageRows(const Image& image, const VideoCommon::IR::ImageCopy& copy,
                                     const VideoCommon::IR::BufferOperand& buffer,
                                     const VideoCommon::IR::ImageOperand& operand) {
    if (!image.CanPackDepthStencil()) {
        return true;
    }
    const uint64_t bpp = operand.bytes_per_pixel;
    return IsD24S8DmaLayout(bpp * copy.length_x, bpp * buffer.pitch,
                            bpp * operand.params.origin.x) &&
           buffer.address % 4 == 0;
}

bool AccelerateDMA::AcceptsImageCopy(const Image& image, const VideoCommon::BufferImageCopy& copy,
                                     uint64_t buffer_size) {
    if (!image.CanPackDepthStencil()) {
        return true;
    }
    const uint32_t level = static_cast<uint32_t>(copy.image_subresource.base_level);
    return copy.image_extent.height <= copy.buffer_image_height &&
           uint64_t{copy.buffer_row_length} * copy.image_extent.height * 4 <= buffer_size &&
           uint64_t{static_cast<uint32_t>(copy.image_offset.x)} + copy.image_extent.width <=
               std::max(image.info.size.width >> level, 1U) &&
           uint64_t{static_cast<uint32_t>(copy.image_offset.y)} + copy.image_extent.height <=
               std::max(image.info.size.height >> level, 1U);
}

} // namespace Vulkan
