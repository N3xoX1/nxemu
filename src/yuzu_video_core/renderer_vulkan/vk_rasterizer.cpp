// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib> // TEMP
#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <memory>
#include <mutex>
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/renderer_vulkan/present/scale_trace.h"
#include "yuzu_video_core/renderer_vulkan/present/scale_capture.h"
#include <optional>

#include "yuzu_video_core/renderer_vulkan/renderer_vulkan.h"

#include "common/asserts.h"
#include "yuzu_common/logging/log.h"
#include <cstring>
#include "common/scope_exit.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "video_settings.h"
#include "yuzu_video_core/buffer_cache/buffer_cache.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/engines/fast_copy.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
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
#include <unordered_map>
#include "yuzu_shader_recompiler/frontend/ampere/program_override.h"
#include "yuzu_video_core/native_program.h"
#include "yuzu_video_core/renderer_vulkan/vk_gpu_timer.h"
#include "yuzu_video_core/renderer_vulkan/vk_pass_profile.h"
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
using Maxwell = Tegra::Engines::Maxwell3D::Regs;
using VideoCommon::ImageViewId;
using VideoCommon::ImageViewType;

namespace {
// Any intervening state, query, barrier or render pass command ends the batch.
struct IndexedDrawBatch {
    static constexpr uint32_t MaxBatchCount = 64;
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

struct DrawParams {
    uint32_t base_instance;
    uint32_t num_instances;
    uint32_t base_vertex;
    uint32_t num_vertices;
    uint32_t first_index;
    bool is_indexed;
};

void LogIndirectMeshDraw() {
    LOG_WARNING(Render_Vulkan, "Indirect mesh draws are not implemented");
}

void LogIndirectMeshDrawOnce() {
    static std::once_flag logged;
    std::call_once(logged, LogIndirectMeshDraw);
}

DrawParams MakeDrawParams(const VideoCommon::IR::DrawArgs& args) {
    DrawParams params{
        .base_instance = args.base_instance,
        .num_instances = args.instance_count,
        .base_vertex = args.indexed != 0 ? static_cast<uint32_t>(args.base_vertex) : args.first,
        .num_vertices = args.count,
        .first_index = args.indexed != 0 ? args.first : 0,
        .is_indexed = args.indexed != 0,
    };
    // 6 triangle vertices per quad, base vertex is part of the index
    // See BindQuadIndexBuffer for more details
    if (args.topology == VideoCommon::IR::Topology::Quads) {
        params.num_vertices = (params.num_vertices / 4) * 6;
        params.base_vertex = 0;
        params.is_indexed = true;
    } else if (args.topology == VideoCommon::IR::Topology::QuadStrip) {
        params.num_vertices = (params.num_vertices - 2) / 2 * 6;
        params.base_vertex = 0;
        params.is_indexed = true;
    }
    return params;
}

} // Anonymous namespace

RasterizerVulkan::RasterizerVulkan(Core::Frontend::EmuWindow& emu_window_, Tegra::GPU& gpu_,
                                   Tegra::MaxwellDeviceMemoryManager& device_memory_,
                                   const Device& device_, MemoryAllocator& memory_allocator_,
                                   StateTracker& state_tracker_, Scheduler& scheduler_)
    : gpu{gpu_}, device_memory{device_memory_}, device{device_},
      has_dynamic_vertex_input{SupportsDirectVertexInput(device)},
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
      fence_manager(*this, gpu, texture_cache, buffer_cache, query_cache, device, scheduler) {
    state_tracker.Configure(pipeline_cache.Features());
    scheduler.SetQueryCache(query_cache);
    pipeline_cache.SetBeforeBlockingLookup([this] { ReleaseDrawLocks(); });
    MasterSemaphore& master_semaphore = scheduler.GetMasterSemaphore();
    lifetime_manager.BindQueueAtomics(
        VideoCommon::QueueId::Graphics, master_semaphore.CurrentTickPtr(),
        master_semaphore.KnownGpuTickPtr(), [&master_semaphore]() -> uint64_t {
            master_semaphore.Refresh();
            return master_semaphore.KnownGpuTick();
        });
    texture_cache.SetLifetimeManager(&lifetime_manager);
    buffer_cache.SetLifetimeManager(&lifetime_manager);
    fence_manager.SetLifetimeManager(&lifetime_manager);
    texture_cache.SetCoherenceManager(&coherence_manager, coherence_mode);
    query_cache.SetCoherenceManager(&coherence_manager);
    if (coherence_mode != VideoCommon::Coherence::ManagerMode::Off ||
        coherence_manager.DependenciesEnabled()) {
        device_memory.SetCoherenceManager(&coherence_manager);
    }
}

RasterizerVulkan::~RasterizerVulkan() {
    // The fence worker still uses the caches until it joins. Their manager outlives them.
    device_memory.SetCoherenceManager(nullptr);
    if (coherence_mode != VideoCommon::Coherence::ManagerMode::Off) {
        coherence_manager.OnFrame(1);
    }
    // Query and buffer caches are destroyed before texture_cache. Drain while
    // all scheduler callbacks and resources are still alive.
    texture_cache.DrainGCReadbacks();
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
    if (program_id == OotNetwork::PROGRAM_ID) {
        oot_network.TrackDraw(blocks.targets->colors[0]);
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
    pipeline->SetEngine(maxwell3d, gpu_memory);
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
        for (unsigned slot = 0; slot < Maxwell::NumRenderTargets; ++slot) {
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
        maxwell3d->dirty.flags[Dirty::PrimitiveRestartEnable] = true;
        maxwell3d->dirty.flags[Dirty::StateEnable] = true;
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
    VideoCommon::IR::MaxwellFrontend& frontend = maxwell3d->draw_manager->IrFrontend();
    if (frontend.HasChanges()) {
        StateTracker::AddChanges(*maxwell3d, frontend.TakeChanges(),
                                 pipeline_cache.DynamicGroups());
    }
}

void RasterizerVulkan::SetDrawBlocks(const VideoCommon::IR::DrawBlocks* blocks) {
    ir_draw = blocks;
    buffer_cache.ir_draw = blocks;
    texture_cache.ir_draw = blocks;
    pipeline_cache.ir_draw = blocks;
}

void RasterizerVulkan::Draw([[maybe_unused]] bool is_indexed, uint32_t instance_count) {
    vtg_instance_count = instance_count;
    TakeBlockChanges();
    if (VideoCommon::IR::GetMode() == VideoCommon::IR::Mode::Verify) [[unlikely]] {
        VerifyDraw(*maxwell3d, *ir_draw);
    }
    PrepareDraw(DrawArguments::Direct, [this](const GraphicsPipeline* pipeline) {
        if (pipeline->IsVtgAsCompute()) {
            DrawVtgAsCompute(pipeline);
            return;
        }
        if (pipeline->IsMesh()) {
            // The vertex count of the draw is the number of workgroups
            const uint32_t groups = ir_draw->command.args.count;
            scheduler.Record([pipeline, groups](vk::CommandBuffer cmdbuf) {
                if (pipeline->IsBuilt()) {
                    cmdbuf.DrawMeshTasksEXT(groups, 1, 1);
                }
            });
            return;
        }
        DrawParams draw_params{MakeDrawParams(ir_draw->command.args)};
        draw_params.first_index += buffer_cache_runtime.FirstIndexBias();
        if (draw_params.is_indexed && device.MaxMultiDrawCount() >= 2 &&
            pipeline->CanGroupDraws() && !ir_draw->transform_feedback->enable) {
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
        VerifyDraw(*maxwell3d, *ir_draw);
    }
    const Tegra::Engines::DrawManager::IndirectParams& params = maxwell3d->draw_manager->GetIndirectParams();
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
        if (pipeline->IsMesh()) {
            LogIndirectMeshDrawOnce();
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

    const auto ScaleSrc = [&](auto dim_f) -> int32_t {
        int32_t dim = static_cast<int32_t>(dim_f);
        return src_rescaling ? videoSettings.resolution_info.ScaleUp(dim) : dim;
    };

    const auto ScaleDst = [&](auto dim_f) -> int32_t {
        int32_t dim = static_cast<int32_t>(dim_f);
        return dst_rescaling ? videoSettings.resolution_info.ScaleUp(dim) : dim;
    };

    Region2D dst_region = {Offset2D{.x = ScaleDst(draw_texture_state.dst_x0),
                                    .y = ScaleDst(draw_texture_state.dst_y0)},
                           Offset2D{.x = ScaleDst(draw_texture_state.dst_x1),
                                    .y = ScaleDst(draw_texture_state.dst_y1)}};
    Region2D src_region = {Offset2D{.x = ScaleSrc(draw_texture_state.src_x0),
                                    .y = ScaleSrc(draw_texture_state.src_y0)},
                           Offset2D{.x = ScaleSrc(draw_texture_state.src_x1),
                                    .y = ScaleSrc(draw_texture_state.src_y1)}};
    Extent3D src_size = {static_cast<uint32_t>(ScaleSrc(texture.size.width)),
                         static_cast<uint32_t>(ScaleSrc(texture.size.height)), texture.size.depth};
    // DrawTexture follows the same scissor selection and scaling as a regular draw.
    const VideoCommon::IR::ViewportsBlock& viewports = *ir_draw->viewports;
    const uint32_t up_scale = dst_rescaling ? videoSettings.resolution_info.up_scale : 1U;
    const uint32_t down_shift = dst_rescaling ? videoSettings.resolution_info.down_shift : 0U;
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
                         sampler->Handle(), dst_region, src_region, src_size, scissor);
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
            Region2D dst_region = {
                Offset2D{.x = clear_rect.rect.offset.x, .y = clear_rect.rect.offset.y},
                Offset2D{.x = clear_rect.rect.offset.x +
                              static_cast<int32_t>(clear_rect.rect.extent.width),
                         .y = clear_rect.rect.offset.y +
                              static_cast<int32_t>(clear_rect.rect.extent.height)}};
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

    const VideoCommon::IR::DepthStencilBlock::Face& stencil = ir_draw->depth_stencil->front;
    if (use_stencil && framebuffer->HasAspectStencilBit() && stencil.write_mask != 0xFF &&
        stencil.write_mask != 0) {
        Region2D dst_region = {
            Offset2D{.x = clear_rect.rect.offset.x, .y = clear_rect.rect.offset.y},
            Offset2D{.x = clear_rect.rect.offset.x + static_cast<int32_t>(clear_rect.rect.extent.width),
                     .y = clear_rect.rect.offset.y +
                          static_cast<int32_t>(clear_rect.rect.extent.height)}};
        if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
            for (uint32_t layer = 0; layer < clear_rect.layerCount; ++layer) {
                const Framebuffer* clear_framebuffer = texture_cache.GetClearFramebuffer(
                    Maxwell::NumRenderTargets, clear_rect.baseArrayLayer + layer);
                blit_image.ClearDepthStencil(clear_framebuffer, use_depth, command.depth_value,
                                             static_cast<uint8_t>(stencil.write_mask),
                                             command.stencil_value, stencil.compare_mask,
                                             dst_region);
            }
        } else {
            blit_image.ClearDepthStencil(
                framebuffer, use_depth, command.depth_value, static_cast<uint8_t>(stencil.write_mask),
                command.stencil_value, stencil.compare_mask, dst_region);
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
            scheduler.RequestClearingRenderpass(framebuffer, clear_bits, Maxwell::NumRenderTargets,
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

    static const bool oot_network_off = std::getenv("NXEMU_OOT_NETWORK_OFF") != nullptr; // TEMP
    if (program_id == OotNetwork::PROGRAM_ID && !oot_network_off && oot_network.ReplaceDispatch(command, *gpu_memory)) {
        return;
    }

    ComputePipeline* pipeline{pipeline_cache.CurrentComputePipeline(command)};
    if (!pipeline) {
        return;
    }
    uint64_t profile_label = 0; // TEMP: native key of the program, for the pass profile
#ifdef NXEMU_VK_PASS_PROFILE
    {
        static std::unordered_map<GPUVAddr, uint64_t> keys;
        const GPUVAddr address = command.program_base + command.program_start;
        auto [it, inserted] = keys.try_emplace(address, 0);
        if (inserted) {
            try {
                it->second = Shader::Ampere::NativeProgramKey(VideoCommon::ReadNativeCode(*gpu_memory, address));
            } catch (...) {
            }
        }
        if (inserted) LOG_INFO(Render_Vulkan, "TEMP clabel {:016x} pipe {}", it->second, static_cast<const void*>(pipeline));
        profile_label = it->second;
        VideoCommon::temp_compute_label = profile_label; // TEMP
        // TEMP measurement: skip the anti-aliasing network whose output pass is replaced
        static const bool skip_network = std::getenv("NXEMU_OOT_SKIP_NETWORK") != nullptr;
        if (skip_network && profile_label == 0x966bfec3ab678da5ULL) {
            return;
        }
    }
#endif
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
                          indirect_offset = offset, profile_label](vk::CommandBuffer cmdbuf) {
            if (pipeline->HasBuildFailed()) {
                return;
            }
#ifdef NXEMU_VK_PASS_PROFILE
            PassProfile::Label(profile_label);
#endif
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
    scheduler.Record([pipeline, dim = command.grid, profile_label](vk::CommandBuffer cmdbuf) {
        if (pipeline->HasBuildFailed()) {
            return;
        }
#ifdef NXEMU_VK_PASS_PROFILE
        PassProfile::Label(profile_label);
#endif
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

void RasterizerVulkan::BindGraphicsUniformBuffer(size_t stage, uint32_t index, GPUVAddr gpu_addr,
                                                 uint32_t size) {
    buffer_cache.BindGraphicsUniformBuffer(stage, index, gpu_addr, size);
}

void Vulkan::RasterizerVulkan::DisableGraphicsUniformBuffer(size_t stage, uint32_t index) {
    buffer_cache.DisableGraphicsUniformBuffer(stage, index);
}

bool RasterizerVulkan::PrefetchUniform(size_t stage, uint32_t index, DAddr device_addr, uint32_t max_size,
                                       VideoCommon::UniformPrefetch& prefetch) {
    return buffer_cache.PrefetchUniform(stage, index, device_addr, max_size, prefetch);
}

uint64_t RasterizerVulkan::UniformPrefetchPosition() {
    return buffer_cache.UniformPrefetchPosition();
}

void RasterizerVulkan::ApplyUniformPrefetch(size_t stage, uint32_t index,
                                            const VideoCommon::UniformPrefetch& prefetch) {
    buffer_cache.ApplyUniformPrefetch(stage, index, prefetch);
}

void RasterizerVulkan::ResetUniformPrefetch(uint64_t position) {
    buffer_cache.ResetUniformPrefetch(position);
}

void RasterizerVulkan::FlushAll() {}

void RasterizerVulkan::FlushRegion(DAddr addr, uint64_t size, VideoCommon::CacheType which) {
    FlushRegionImpl(addr, size, which, false);
}

void RasterizerVulkan::FlushNativeRegion(DAddr addr, uint64_t size) {
    FlushRegionImpl(addr, size, VideoCommon::CacheType::All, true);
}

void RasterizerVulkan::FlushRegionImpl(DAddr addr, uint64_t size, VideoCommon::CacheType which,
                                      bool native_read) {
    if (addr == 0 || size == 0) {
        return;
    }
    // Registered pages retain the existing lock/download/fence path.
    which = device_memory.FilterFlushCaches(addr, size, which);
    if (False(which & (VideoCommon::CacheType::TextureCache |
                       VideoCommon::CacheType::BufferCache |
                       VideoCommon::CacheType::QueryCache))) {
        return;
    }
    if (True(which & VideoCommon::CacheType::TextureCache)) {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.DownloadMemory(addr, size, native_read);
    }
    if ((True(which & VideoCommon::CacheType::BufferCache))) {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.DownloadMemory(addr, size);
    }
    if ((True(which & VideoCommon::CacheType::QueryCache))) {
        query_cache.FlushRegion(addr, size);
    }
}

bool RasterizerVulkan::MayFlushSharedPage(DAddr addr, uint64_t size) {
    return buffer_cache.MayHaveGpuWrites(addr, size) ||
           texture_cache.MayHaveUnpublishedReadImage(addr, size);
}

bool RasterizerVulkan::MayHaveComputeWrites(DAddr addr, uint64_t size) {
    return coherence_manager.MayHaveComputeWrites(addr, size);
}

uint64_t RasterizerVulkan::ComputeWriteEpoch() {
    return coherence_manager.ComputeWriteEpoch();
}

bool RasterizerVulkan::AwaitsProtectedDownload(DAddr addr, uint64_t size) {
    return ((!Settings::IsReadbackWaitSkipped() || buffer_cache.HasReadCachedProtectedDownloads()) &&
            buffer_cache.AwaitsProtectedDownload(addr, size)) ||
           query_cache.AwaitsProtectedResult(addr, size);
}

bool RasterizerVulkan::AwaitsProtectedBufferDownload(DAddr addr, uint64_t size) {
    return coherence_manager.AwaitsProtectedBufferOrImageDownload(addr, size);
}

bool RasterizerVulkan::HasReadCachedProtectedDownloads() const {
    return buffer_cache.HasReadCachedProtectedDownloads() ||
           texture_cache.HasReadCachedProtectedDownloads();
}

void RasterizerVulkan::WaitProtectedBufferDownloads(DAddr addr, uint64_t size) {
    buffer_cache.WaitProtectedDownload(addr, size);
    texture_cache.WaitProtectedDownload(addr, size);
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

bool RasterizerVulkan::CommitReadbacksForEarlySignal() {
    // Without CPU faults on pending readbacks, fast readback accepts stale reads.
    if (!device_memory.ProtectsReadCachedPages()) {
        return true;
    }
    // Readbacks are protected when they are committed, and the CPU can read them as soon as
    // the signal is published.
    bool pending;
    {
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        pending = buffer_cache.HasUncommittedFlushes() || texture_cache.HasUncommittedFlushes();
    }
    if (pending) {
        fence_manager.SignalReference();
    }
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    return !texture_cache.HasUnprotectedDownloads() && !buffer_cache.HasUnprotectedDownloads();
}

void RasterizerVulkan::DiscardReadbacksForEarlySignal(DAddr addr, uint64_t size) {
    std::scoped_lock lock{buffer_cache.mutex};
    if (buffer_cache.IsRegionGpuModified(addr, size)) {
        buffer_cache.EngineWriteMemory(addr, size);
    }
}

VideoCore::SharedPageAccess RasterizerVulkan::ObserveSharedPage(DAddr addr, uint64_t size) {
    bool deferred = false;
    {
        std::scoped_lock lock{buffer_cache.mutex};
        if (buffer_cache.IsRegionGpuModified(addr, size)) {
            if (!buffer_cache.IsGpuModifiedRegionProtected(addr, size)) {
                return VideoCore::SharedPageAccess::Flush;
            }
            if (!Settings::IsReadbackWaitSkipped() ||
                buffer_cache.HasReadCachedProtectedDownloads()) {
                deferred = true;
            }
        }
    }
    std::scoped_lock lock{texture_cache.mutex};
    if (texture_cache.ObserveReadImages(addr, size)) {
        return VideoCore::SharedPageAccess::Flush;
    }
    return deferred ? VideoCore::SharedPageAccess::Deferred : VideoCore::SharedPageAccess::Current;
}

bool RasterizerVulkan::MustFlushRegion(DAddr addr, uint64_t size, VideoCommon::CacheType which) {
    which = device_memory.FilterFlushCaches(addr, size, which);
    if ((True(which & VideoCommon::CacheType::BufferCache))) {
        if (buffer_cache.MayHaveGpuWrites(addr, size)) {
            std::scoped_lock lock{buffer_cache.mutex};
            if (buffer_cache.IsRegionGpuModified(addr, size)) {
                return true;
            }
        }
    }
    // Query results not yet written to guest memory must be flushed at any accuracy.
    if (True(which & VideoCommon::CacheType::QueryCache) &&
        query_cache.IsRegionGpuModified(addr, size)) {
        return true;
    }
    if (!videoSettings.check_modified_textures) {
        return false;
    }
    if (True(which & VideoCommon::CacheType::TextureCache)) {
        std::scoped_lock lock{texture_cache.mutex};
        return texture_cache.IsRegionGpuModified(addr, size);
    }
    return false;
}

RasterizerDownloadArea RasterizerVulkan::GetFlushArea(DAddr addr, uint64_t size) {
    if (True(device_memory.FilterFlushCaches(addr, size, VideoCommon::CacheType::TextureCache))) {
        std::scoped_lock lock{texture_cache.mutex};
        std::optional<RasterizerDownloadArea> area = texture_cache.GetFlushArea(addr, size);
        if (area) {
            return *area;
        }
    }
    RasterizerDownloadArea new_area{
        .startAddress = Common::AlignDown(addr, Core::DEVICE_PAGESIZE),
        .endAddress = Common::AlignUp(addr + size, Core::DEVICE_PAGESIZE),
        .preemtive = true,
    };
    return new_area;
}

void RasterizerVulkan::InvalidateRegion(DAddr addr, uint64_t size, VideoCommon::CacheType which) {
    if (addr == 0 || size == 0) {
        return;
    }
    if (True(which & VideoCommon::CacheType::TextureCache)) {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.WriteMemory(addr, size,
                                  VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw);
    }
    if ((True(which & VideoCommon::CacheType::BufferCache))) {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.WriteMemory(addr, size);
    }
    if ((True(which & VideoCommon::CacheType::QueryCache))) {
        query_cache.InvalidateRegion(addr, size);
    }
    if ((True(which & VideoCommon::CacheType::ShaderCache))) {
        pipeline_cache.InvalidateRegion(addr, size);
    }
}

void RasterizerVulkan::InnerInvalidation(std::span<const std::pair<DAddr, std::size_t>> sequences) {
    InvalidateInner(sequences, false);
}

void RasterizerVulkan::InnerConstBufferInvalidation(
    std::span<const std::pair<DAddr, std::size_t>> sequences) {
    InvalidateInner(sequences, true);
}

void RasterizerVulkan::InvalidateInner(std::span<const std::pair<DAddr, std::size_t>> sequences,
                                       bool const_buffer_uploads) {
    // Mostly constant buffer data written before a draw: skip the caches with nothing in those pages
    VideoCommon::CacheType caches = VideoCommon::CacheType::None;
    for (const auto& [addr, size] : sequences) {
        caches |= device_memory.FilterFlushCaches(
            addr, size,
            VideoCommon::CacheType::TextureCache | VideoCommon::CacheType::QueryCache |
                VideoCommon::CacheType::ShaderCache);
    }
    if (True(caches & VideoCommon::CacheType::TextureCache)) {
        std::scoped_lock lock{texture_cache.mutex};
        const bool keep_tracked = VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw;
        for (const auto& [addr, size] : sequences) {
            texture_cache.WriteMemory(addr, size, keep_tracked);
        }
    }
    {
        std::scoped_lock lock{buffer_cache.mutex};
        for (const auto& [addr, size] : sequences) {
            // Maxwell3D journals constant buffer uploads for the bindings that read them
            if (const_buffer_uploads) {
                buffer_cache.ConstBufferWriteMemory(addr, size);
            } else {
                buffer_cache.EngineWriteMemory(addr, size);
            }
        }
    }
    if (True(caches & VideoCommon::CacheType::QueryCache)) {
        for (const auto& [addr, size] : sequences) {
            query_cache.InvalidateRegion(addr, size);
        }
    }
    if (True(caches & VideoCommon::CacheType::ShaderCache)) {
        pipeline_cache.InvalidateRegions(sequences);
    } else {
        // Shaders marked for removal by an unmap still leave the lookup cache here
        pipeline_cache.SyncGuestHost();
    }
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

bool RasterizerVulkan::OnCPUWrite(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return false;
    }

    const VideoCommon::CacheType requested = VideoCommon::CacheType::BufferCache | VideoCommon::CacheType::TextureCache;
    const VideoCommon::CacheType caches = device_memory.FilterFlushCaches(addr, size, requested);
    if (False(caches & VideoCommon::CacheType::BufferCache)) {
        if (coherence_mode == VideoCommon::Coherence::ManagerMode::Verify) [[unlikely]] {
            (void)coherence_manager.CheckDeviceCpuWrite(device_memory, addr, size, false, false,
                                                        true);
        }
    }

    if (True(caches & VideoCommon::CacheType::BufferCache)) {
        std::scoped_lock lock{buffer_cache.mutex};
        if (buffer_cache.OnCPUWrite(addr, size)) {
            return true;
        }
    }

    if (True(caches & VideoCommon::CacheType::TextureCache)) {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.WriteMemory(addr, size);
    }

    pipeline_cache.InvalidateRegion(addr, size);
    if (caches != VideoCommon::CacheType::None) {
        // Direct CPU fault handled without deferring to GPUDirtyMemoryManager / OnCacheInvalidation.
        coherence_manager.RecordDeviceWrite(device_memory, addr, size,
                                            [&] { return scheduler.CurrentTick(); });
    }
    return false;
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

bool RasterizerVulkan::IsReadCachedOnlyForQueryResults(DAddr addr, uint64_t size) const {
    // Other caches may track the page, but none needs a download on a CPU read
    const DAddr end = addr + size;
    for (DAddr page = Common::AlignDown(addr, Core::DEVICE_PAGESIZE); page < end;
         page += Core::DEVICE_PAGESIZE) {
        if (!query_cache.HoldsResultPage(page) ||
            !device_memory.IsReadCachedOnce(page, Core::DEVICE_PAGESIZE)) {
            return false;
        }
    }
    return true;
}

void RasterizerVulkan::OnGuestSynchronization() {
    // Writes to pages already CPU-modified go unreported
    buffer_cache.OnGuestSynchronization();
    texture_cache.OnGuestSynchronization();
}

void RasterizerVulkan::OnCacheInvalidation(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return;
    }
    {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.WriteMemory(addr, size);
    }
    {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.WriteMemory(addr, size);
    }
    pipeline_cache.InvalidateRegion(addr, size);
}

uint64_t RasterizerVulkan::OnCacheInvalidationAhead(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return 0;
    }
    uint64_t invalidated = 0;
    {
        // Checks GPU writes and invalidates under one lock: a draw can not mark the range
        // GPU-modified in between
        std::scoped_lock lock{buffer_cache.mutex};
        invalidated = buffer_cache.WriteMemoryAhead(addr, size);
    }
    return invalidated;
}

void RasterizerVulkan::OnCoarseCacheInvalidation(DAddr addr, uint64_t size) {
    if (addr == 0 || size == 0) {
        return;
    }
    const VideoCommon::CacheType caches = device_memory.FilterFlushCaches(
        addr, size, VideoCommon::CacheType::BufferCache | VideoCommon::CacheType::TextureCache);
    if (True(caches & VideoCommon::CacheType::TextureCache)) {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.WriteMemory(addr, size);
    }
    if (True(caches & VideoCommon::CacheType::BufferCache)) {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.CoarseWriteMemory(addr, size);
    }
    pipeline_cache.InvalidateRegion(addr, size);
}

void RasterizerVulkan::InvalidateGPUCache() {
    gpu.InvalidateGPUCache();
}

void RasterizerVulkan::UnmapMemory(DAddr addr, uint64_t size) {
    {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.UnmapMemory(addr, size);
    }
    {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.InvalidateMemory(addr, size);
    }
    pipeline_cache.OnCacheInvalidation(addr, size);
}

void RasterizerVulkan::ModifyGPUMemory(size_t as_id, GPUVAddr addr, uint64_t size, bool preserve_contents) {
    {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.UnmapGPUMemory(as_id, addr, size, preserve_contents);
    }
}

void RasterizerVulkan::SignalFence(std::function<void()>&& func) {
    fence_manager.SignalQueryFence(std::move(func));
}

void RasterizerVulkan::SignalMemoryOperationFence(std::function<void()>&& func) {
    fence_manager.SignalMemoryOperationFence(std::move(func));
}

void RasterizerVulkan::WaitForFence() {
    // The fence thread takes the cache locks
    ReleaseDrawLocks();
    fence_manager.WaitForFence();
}

void RasterizerVulkan::SyncOperation(std::function<void()>&& func) {
    fence_manager.SyncOperation(std::move(func));
}

void RasterizerVulkan::SignalFenceAtListEnd(std::function<void()>&& func) {
    fence_manager.SignalFenceAtListEnd(std::move(func));
}

void RasterizerVulkan::SignalSyncPoint(uint32_t value) {
    fence_manager.SignalSyncPoint(value);
}

void RasterizerVulkan::SignalSyncPointPassedAtDecode(uint32_t value) {
    fence_manager.SignalSyncPointPassedAtDecode(value);
}

void RasterizerVulkan::SignalReference() {
    fence_manager.SignalReference();
}

void RasterizerVulkan::ReleaseFences(bool force) {
    ReleaseDrawLocks();
    fence_manager.WaitPendingFences(force);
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
    } else if (scheduler.RequestOutsideRenderPassOperationContext(IdleBarrierStages())) {
        scheduler.MarkExecutionIdle();
    } else if (!scheduler.IsExecutionIdle()) {
        IdleBarrier(false);
        scheduler.MarkExecutionIdle();
    }
    fence_manager.SignalOrdering();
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
    if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
        scheduler.RequestOutsideRenderPassOperationContext();
    }
    // As in Ryubing, apply the texture barrier when shaders wrote to images. Ending the render
    // pass on every call would split render passes for no reason on other drivers.
    if (image_write_stages != 0) {
        FragmentBarrier();
    }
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

RasterizerVulkan::FrameDraws RasterizerVulkan::TakeFrameDraws() {
    bool new_render_targets{};
    {
        std::scoped_lock lock{texture_cache.mutex};
        new_render_targets = texture_cache.TakeNewRenderTargets();
    }
    return {std::exchange(frame_draws, 0), std::exchange(frame_skipped_draws, 0),
            new_render_targets};
}

void RasterizerVulkan::TickFrame() {
#ifdef NXEMU_VK_PASS_PROFILE
    static const bool profile_passes = std::getenv("NXEMU_VK_PASS_CSV") != nullptr;
    if (profile_passes) {
        scheduler.Record([](vk::CommandBuffer) { GpuTimer::NextFrame(); });
    }
#endif
    if (coherence_mode != VideoCommon::Coherence::ManagerMode::Off) [[unlikely]] {
        coherence_manager.OnFrame();
    }
    VideoCommon::IR::OnFrame();
    pipeline_cache.RecordDiagnosticFrame();
    draw_counter = 0;
    if (lifetime_manager.GetStats().pending_objects != 0) {
        lifetime_manager.RefreshTimelines();
    }
    if (coherence_manager.DependenciesEnabled()) [[unlikely]] {
        VideoCommon::Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
        VideoCommon::TimelinePoint completed{};
        completed.ticks[static_cast<std::size_t>(VideoCommon::QueueId::Graphics)] =
            scheduler.GetMasterSemaphore().KnownGpuTick();
        if (deps.PruneOnCompleteEnabled()) {
            (void)deps.PruneCompleted(completed);
        } else {
            deps.CollectRetiredResources(completed);
        }
        deps.RecordFrameSample();
    }
    fence_manager.TickFrame();
    staging_pool.TickFrame();
    query_cache.ReleaseIdleResultPages();
    {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.TickFrame();
    }
    {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.TickFrame();
    }
}

bool RasterizerVulkan::AccelerateConditionalRendering() {
    if (coherence_manager.DependenciesEnabled() && maxwell3d && gpu_memory) [[unlikely]] {
        const VideoCommon::IR::Predicate predicate = maxwell3d->CurrentPredicate();
        if (predicate.mode != VideoCommon::IR::Predicate::Mode::Disabled &&
            predicate.address != 0) {
            VideoCommon::Coherence::PhysicalDependencyTracker& deps =
                coherence_manager.Dependencies();
            const uint64_t bytes =
                predicate.mode != VideoCommon::IR::Predicate::Mode::Conditional ? 24 : 8;
            VideoCommon::Coherence::ScopedDependencyCommand dep_cmd(
                &deps, VideoCommon::Coherence::CommandDescriptor{
                           .kind = VideoCommon::Coherence::CommandClass::Query,
                           .tick = scheduler.CurrentTick(),
                           .mapping_gen = coherence_manager.MappingGeneration(),
                           .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                       });
            deps.AddGuestAccess(*gpu_memory, device_memory, predicate.address, bytes,
                                VideoCommon::Coherence::AccessIntent::Read,
                                VideoCommon::Coherence::AccessStage::Query,
                                VideoCommon::Coherence::ResourceRef{
                                    .domain = VideoCommon::Coherence::ResourceDomain::Query,
                                });
        }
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

bool RasterizerVulkan::AccelerateSurfaceCopy(const VideoCommon::IR::BlitSurface& src,
                                             const VideoCommon::IR::BlitSurface& dst,
                                             const VideoCommon::IR::BlitConfig& copy_config) {
    std::scoped_lock lock{texture_cache.mutex};
    return texture_cache.BlitImage(dst, src, copy_config);
}

VideoCore::AccelerateDMAInterface& RasterizerVulkan::AccessAccelerateDMA() {
    return accelerate_dma;
}

void RasterizerVulkan::AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                                std::span<const uint8_t> memory) {
    VideoCommon::Coherence::ScopedDependencyCommand dep_cmd;
    if (coherence_manager.DependenciesEnabled() && gpu_memory) [[unlikely]] {
        VideoCommon::Coherence::PhysicalDependencyTracker& deps = coherence_manager.Dependencies();
        dep_cmd.Begin(&deps, VideoCommon::Coherence::CommandDescriptor{
                                 .kind = VideoCommon::Coherence::CommandClass::InlineUpload,
                                 .tick = scheduler.CurrentTick(),
                                 .mapping_gen = coherence_manager.MappingGeneration(),
                                 .gpu_mapping_gen = gpu_memory->MappingGeneration(),
                             });
        deps.AddGuestAccess(*gpu_memory, device_memory, address, copy_size,
                            VideoCommon::Coherence::AccessIntent::Write,
                            VideoCommon::Coherence::AccessStage::Transfer);
    }
    std::optional<DAddr> cpu_addr = gpu_memory->GpuToCpuAddress(address);
    if (!cpu_addr) [[unlikely]] {
        gpu_memory->WriteBlock(address, memory.data(), copy_size);
        return;
    }
    gpu_memory->WriteBlockUnsafe(address, memory.data(), copy_size);
    {
        std::unique_lock<Common::RecursiveMutex> lock{buffer_cache.mutex};
        if (!buffer_cache.InlineMemory(*cpu_addr, copy_size, memory)) {
            buffer_cache.EngineWriteMemory(*cpu_addr, copy_size);
        }
    }
    {
        std::scoped_lock lock_texture{texture_cache.mutex};
        texture_cache.WriteMemory(*cpu_addr, copy_size,
                                  VideoCore::gpu_thread_role == VideoCore::GpuThreadRole::Draw);
    }
    pipeline_cache.InvalidateRegion(*cpu_addr, copy_size);
    query_cache.InvalidateRegion(*cpu_addr, copy_size);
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

void RasterizerVulkan::LoadDiskResources(uint64_t title_id, std::stop_token stop_loading,
                                         const VideoCore::DiskResourceLoadCallback& callback, std::string_view content_identity, [[maybe_unused]] std::string_view game_path, std::string_view game_context, VideoCore::ShaderImportRequest* import) {
    pipeline_cache.LoadDiskResources(title_id, stop_loading, callback, content_identity, game_path, game_context, import);
    if (pipeline_cache.NeedsGuestRegisters()) {
        std::scoped_lock lk{config_mutex};
        for (const size_t storage_id : active_channel_ids) {
            Tegra::Engines::Maxwell3D& m3d = channel_storage[storage_id].maxwell3d;
            m3d.dirty.SetKeepGpuRegs(true);
            m3d.SyncIrOnlyRegs();
        }
    }
}

void RasterizerVulkan::FlushWork(const VideoCommon::IR::DrawBlocks* draw) {
#ifdef ANDROID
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

AccelerateDMA::AccelerateDMA(BufferCache& buffer_cache_, TextureCache& texture_cache_,
                             Scheduler& scheduler_)
    : buffer_cache{buffer_cache_}, texture_cache{texture_cache_}, scheduler{scheduler_} {}

bool AccelerateDMA::BufferClear(const VideoCommon::IR::BufferClearCommand& command) {
    const auto& [src_address, amount, value] = command;
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    if (!buffer_cache.AcceptsDMAClear(src_address, amount)) {
        // MaxwellDMA writes through tracked guest memory, which notifies the texture cache
        return false;
    }
    // An accelerated clear bypasses the normal tracked guest write.
    texture_cache.NotifyUnsafeWrite(src_address, amount * sizeof(uint32_t),
                                    VideoCommon::NULL_IMAGE_ID, true);
    return buffer_cache.DMAClear(src_address, amount, value);
}

bool AccelerateDMA::BufferCopy(const VideoCommon::IR::BufferCopyCommand& command) {
    const auto& [src_address, dest_address, amount] = command;
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    if (!buffer_cache.AcceptsDMACopy(src_address, dest_address, amount)) {
        // MaxwellDMA copies it through tracked writes, which notify the texture cache
        return false;
    }
    // Before the copy writes guest memory: images it covers in part publish their other bytes
    texture_cache.NotifyUnsafeWrite(dest_address, amount, VideoCommon::NULL_IMAGE_ID, true);
    return buffer_cache.DMACopy(src_address, dest_address, amount);
}

template <bool IS_IMAGE_UPLOAD>
bool AccelerateDMA::DmaBufferImageCopy(const VideoCommon::IR::ImageCopy& copy_info,
                                       const VideoCommon::IR::BufferOperand& buffer_operand,
                                       const VideoCommon::IR::ImageOperand& image_operand) {
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    const VideoCommon::ImageId image_id = texture_cache.DmaImageId(image_operand, IS_IMAGE_UPLOAD);
    if (image_id == VideoCommon::NULL_IMAGE_ID) {
        return false;
    }
    const uint64_t full_buffer_size = static_cast<uint64_t>(buffer_operand.pitch) * buffer_operand.height;
    if (full_buffer_size == 0 || full_buffer_size > (std::numeric_limits<uint32_t>::max)()) {
        return false;
    }
    const uint32_t buffer_size = static_cast<uint32_t>(full_buffer_size);
    const uint32_t required_alignment =
        IS_IMAGE_UPLOAD ? 1U : BytesPerBlock(texture_cache.ImageFormat(image_id));
    if (!buffer_cache.CanObtainContinuousBuffer(buffer_operand.address, buffer_size,
                                                required_alignment)) {
        return false;
    }
    if constexpr (!IS_IMAGE_UPLOAD) {
        // A packed depth-stencil download copies whole 32-bit texels row by row: the rows must
        // be texel-aligned, else the copy is left to the CPU path.
        if (texture_cache.GetImage(image_id).CanPackDepthStencil()) {
            const uint64_t bpp = image_operand.bytes_per_pixel;
            if (!IsD24S8DmaLayout(bpp * copy_info.length_x, bpp * buffer_operand.pitch,
                                  bpp * image_operand.params.origin.x) ||
                buffer_operand.address % 4 != 0) {
                return false;
            }
        }
    }
    if constexpr (!IS_IMAGE_UPLOAD) {
        // Before ObtainBuffer reads guest memory into the buffer: the copy writes rows with
        // padding between them, and the buffer writes all of it back.
        texture_cache.NotifyUnsafeWrite(buffer_operand.address, buffer_size, image_id, false);
    }
    static constexpr VideoCommon::ObtainBufferSynchronize sync_info = VideoCommon::ObtainBufferSynchronize::FullSynchronize;
    const VideoCommon::ObtainBufferOperation post_op = IS_IMAGE_UPLOAD ? VideoCommon::ObtainBufferOperation::DoNothing
                                         : VideoCommon::ObtainBufferOperation::MarkAsWritten;
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(buffer_operand.address, buffer_size, sync_info, post_op);
    // The image copy runs in order: later uploads to these bytes must not move ahead of it.
    buffer->MarkUsage(offset, buffer_size);

    const auto [image, copy] = texture_cache.DmaBufferImageCopy(
        copy_info, buffer_operand, image_operand, image_id, IS_IMAGE_UPLOAD);
    const std::span copy_span{&copy, 1};

    if constexpr (IS_IMAGE_UPLOAD) {
        texture_cache.PrepareImage(image_id, true, false);
        image->UploadMemory(buffer->Handle(), offset, copy_span);
    } else {
        // A buffer other than the checked one can hold the range: the copy needs a texel
        // aligned offset
        if (offset % BytesPerBlock(image->info.format) != 0) {
            return false;
        }
        if (image->CanPackDepthStencil()) {
            const uint32_t level = static_cast<uint32_t>(copy.image_subresource.base_level);
            if (copy.image_extent.height > copy.buffer_image_height ||
                uint64_t{copy.buffer_row_length} * copy.image_extent.height * 4 > full_buffer_size ||
                uint64_t{static_cast<uint32_t>(copy.image_offset.x)} + copy.image_extent.width >
                    std::max(image->info.size.width >> level, 1U) ||
                uint64_t{static_cast<uint32_t>(copy.image_offset.y)} + copy.image_extent.height >
                    std::max(image->info.size.height >> level, 1U)) {
                return false;
            }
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

bool AccelerateDMA::ImageToImage(Tegra::MemoryManager& gpu_memory,
                                 const VideoCommon::IR::ImageCopy& copy_info,
                                 const VideoCommon::IR::ImageOperand& src,
                                 const VideoCommon::IR::ImageOperand& dst) {
    const size_t size = Tegra::Engines::DmaImageCopySize(copy_info, src, dst);
    if (size == 0) {
        return false;
    }
    Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
    const std::optional<DAddr> cpu_src = gpu_memory.GpuToCpuAddress(src.address);
    const std::optional<DAddr> cpu_dst = gpu_memory.GpuToCpuAddress(dst.address);
    if (!cpu_src || !cpu_dst || gpu_memory.MaxContinuousRange(src.address, size) != size ||
        gpu_memory.MaxContinuousRange(dst.address, size) != size ||
        buffer_cache.IsRegionRegistered(*cpu_src, size) ||
        buffer_cache.IsRegionRegistered(*cpu_dst, size)) {
        return false;
    }
    return texture_cache.DmaImageToImage(copy_info, src, dst);
}

void RasterizerVulkan::InitializeChannel(Tegra::Control::ChannelState& channel) {
    CreateChannel(channel);
    {
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        texture_cache.CreateChannel(channel);
        buffer_cache.CreateChannel(channel);
    }
    pipeline_cache.CreateChannel(channel);
    query_cache.CreateChannel(channel);
    state_tracker.SetupTables(channel);
    if (pipeline_cache.NeedsGuestRegisters()) {
        channel.maxwell_3d->dirty.SetKeepGpuRegs(true);
    }
}

void RasterizerVulkan::BindChannel(Tegra::Control::ChannelState& channel) {
    const int32_t channel_id = channel.bind_id;
    BindToChannel(channel_id);
    {
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        texture_cache.BindToChannel(channel_id);
        buffer_cache.BindToChannel(channel_id);
    }
    pipeline_cache.BindToChannel(channel_id);
    query_cache.BindToChannel(channel_id);
    SetDrawBlocks(&channel.maxwell_3d->draw_manager->IrFrontend().Blocks());
    state_tracker.ChangeChannel(channel);
    state_tracker.InvalidateState();
}

void RasterizerVulkan::ReleaseChannel(int32_t channel_id) {
    EraseChannel(channel_id);
    if (current_channel_id == UNSET_CHANNEL) {
        // The blocks belong to the channel
        SetDrawBlocks(nullptr);
    }
    {
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        texture_cache.EraseChannel(channel_id);
        buffer_cache.EraseChannel(channel_id);
    }
    pipeline_cache.EraseChannel(channel_id);
    query_cache.EraseChannel(channel_id);
}
} // namespace Vulkan
