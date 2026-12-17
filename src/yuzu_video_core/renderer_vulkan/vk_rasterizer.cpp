// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "surface_clip_state.h"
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

#include "yuzu_common/yuzu_assert.h"
#include "yuzu_common/logging/log.h"
#include <cstring>
#include "yuzu_common/scope_exit.h"
#include "video_settings.h"
#include "yuzu_video_core/buffer_cache/buffer_cache.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/engines/fast_copy.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/renderer_vulkan/blit_image.h"
#include "yuzu_video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "yuzu_video_core/renderer_vulkan/maxwell_to_vk.h"
#include "yuzu_video_core/renderer_vulkan/vk_buffer_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "yuzu_video_core/renderer_vulkan/vk_depth_stencil_download.h"
#include "yuzu_video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_query_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_rasterizer.h"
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
using MaxwellDrawState = Tegra::Engines::DrawManager::State;
using VideoCommon::ImageViewId;
using VideoCommon::ImageViewType;

namespace {
struct DrawParams {
    u32 base_instance;
    u32 num_instances;
    u32 base_vertex;
    u32 num_vertices;
    u32 first_index;
    bool is_indexed;
};

/// Returns the depth offset that lets ordered depth tests pass on values a 24-bit buffer would
/// store as equal, for hosts that keep those buffers in a floating point format
// TODO: confirm on AMD for safety
float EmulatedDepthCompareOffset(const Device& device, const VideoCommon::IR::DrawBlocks& blocks) {
    const VideoCommon::IR::DepthStencilBlock& state = *blocks.depth_stencil;
    if (device.SupportsD24DepthBuffer() || state.depth_test == 0 || state.depth_write != 0) {
        return 0.0f;
    }
    switch (blocks.targets->depth_format) {
    case VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM:
    case VideoCore::Surface::PixelFormat::D24_UNORM_S8_UINT:
    case VideoCore::Surface::PixelFormat::X8_D24_UNORM:
        break;
    default:
        return 0.0f;
    }
    static constexpr float step = 1.0f / 16777215.0f;
    switch (state.depth_compare) {
    case VideoCommon::IR::CompareOp::GreaterEqual:
        return step;
    case VideoCommon::IR::CompareOp::LessEqual:
        return -step;
    default:
        return 0.0f;
    }
}

float EmulatedDepthCompareOffset(const Device& device, const Maxwell& regs) {
    if (device.SupportsD24DepthBuffer() || regs.depth_test_enable == 0 ||
        regs.depth_write_enabled != 0) {
        return 0.0f;
    }
    const bool is_d24 = regs.zeta.format == Tegra::DepthFormat::Z24_UNORM_S8_UINT ||
                        regs.zeta.format == Tegra::DepthFormat::X8Z24_UNORM ||
                        regs.zeta.format == Tegra::DepthFormat::S8Z24_UNORM ||
                        regs.zeta.format == Tegra::DepthFormat::V8Z24_UNORM;
    if (!is_d24) {
        return 0.0f;
    }
    static constexpr float step = 1.0f / 16777215.0f;
    switch (regs.depth_test_func) {
    case Maxwell::ComparisonOp::GreaterEqual_D3D:
    case Maxwell::ComparisonOp::GreaterEqual_GL:
        return step;
    case Maxwell::ComparisonOp::LessEqual_D3D:
    case Maxwell::ComparisonOp::LessEqual_GL:
        return -step;
    default:
        return 0.0f;
    }
}

struct ViewportTransform {
    float scale_x, scale_y, scale_z;
    float translate_x, translate_y, translate_z;
    bool negative_y;
    bool lower_left;
    bool minus_one_to_one;
    u32 clip_height;
};

float ScaleViewportValue(float value, float scale) {
    float new_value = value * scale;
    if (scale < 1.0f) {
        const bool sign = std::signbit(value);
        new_value = std::round(std::abs(new_value));
        new_value = sign ? -new_value : new_value;
    }
    return new_value;
}

/// A viewport in host pixels, adapted to what the host can do
VkViewport MakeHostViewport(const Device& device, float x, float y, float width, float height,
                            float min_depth, float max_depth, bool negative_y) {
    if (!device.IsNvViewportSwizzleSupported() && negative_y) {
        // Flip by viewport height
        y += height;
        height = -height;
    }
    VkViewport viewport{
        .x = x,
        .y = y,
        .width = width != 0.0f ? width : 1.0f,
        .height = height != 0.0f ? height : 1.0f,
        .minDepth = min_depth,
        .maxDepth = max_depth,
    };
    if (!device.IsExtDepthRangeUnrestrictedSupported()) {
        viewport.minDepth = std::clamp(viewport.minDepth, 0.0f, 1.0f);
        viewport.maxDepth = std::clamp(viewport.maxDepth, 0.0f, 1.0f);
    }
    return viewport;
}

VkViewport MakeViewport(const Device& device, const ViewportTransform& src, float scale,
                        float depth_offset) {
    const auto conv = [scale](float value) { return ScaleViewportValue(value, scale); };
    const float x = conv(src.translate_x - src.scale_x);
    const float width = conv(src.scale_x * 2.0f);
    float y = conv(src.translate_y - src.scale_y);
    float height = conv(src.scale_y * 2.0f);

    if (src.lower_left) {
        FlipLowerLeftViewportY(y, height, conv(static_cast<f32>(src.clip_height)));
    }

    const float reduce_z = src.minus_one_to_one ? 1.0f : 0.0f;
    return MakeHostViewport(device, x, y, width, height,
                            src.translate_z - src.scale_z * reduce_z + depth_offset,
                            src.translate_z + src.scale_z + depth_offset, src.negative_y);
}

VkRect2D MakeScissor(bool enabled, s32 min_x, s32 max_x, s32 min_y, s32 max_y, bool lower_left,
                     s32 clip_height, u32 up_scale, u32 down_shift) {
    if (!enabled) {
        return VkRect2D{.offset = {0, 0},
                        .extent = {static_cast<u32>(std::numeric_limits<s32>::max()),
                                   static_cast<u32>(std::numeric_limits<s32>::max())}};
    }
    const auto scale_up = [&](s32 value) -> s32 {
        if (value == 0) {
            return 0U;
        }
        const s32 upset = value * up_scale;
        s32 acumm = 0;
        if ((up_scale >> down_shift) == 0) {
            acumm = upset % 2;
        }
        const s32 converted_value = (value * up_scale) >> down_shift;
        return value < 0 ? std::min<s32>(converted_value - acumm, -1)
                         : std::max<s32>(converted_value + acumm, 1);
    };
    if (lower_left) {
        FlipLowerLeftScissorY(min_y, max_y, clip_height);
    }
    min_y = std::max(min_y, 0);
    max_y = std::max(max_y, 0);
    VkRect2D scissor;
    scissor.offset.x = scale_up(min_x);
    scissor.offset.y = scale_up(min_y);
    scissor.extent.width = scale_up(max_x - min_x);
    scissor.extent.height = scale_up(max_y - min_y);
    return scissor;
}

} // Anonymous namespace

VkViewport GetViewportState(const Device& device, const Maxwell& regs, size_t index, float scale,
                            float depth_offset) {
    const Maxwell::ViewportTransform& src = regs.viewport_transform[index];
    return MakeViewport(device,
                        {src.scale_x, src.scale_y, src.scale_z,
                         src.translate_x, src.translate_y, src.translate_z,
                         src.swizzle.y == Maxwell::ViewportSwizzle::NegativeY,
                         regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft,
                         regs.depth_mode == Maxwell::DepthMode::MinusOneToOne,
                         regs.surface_clip.height},
                        scale, depth_offset);
}

VkViewport GetViewportState(const Device& device, const VideoCommon::IR::ViewportsBlock& block,
                            size_t index, float scale, float depth_offset) {
    const VideoCommon::IR::ViewportsBlock::Viewport& src = block.viewports[index];
    return MakeHostViewport(device, ScaleViewportValue(src.x, scale),
                            ScaleViewportValue(src.y, scale), ScaleViewportValue(src.width, scale),
                            ScaleViewportValue(src.height, scale), src.min_depth + depth_offset,
                            src.max_depth + depth_offset,
                            src.swizzle[1] == VideoCommon::IR::ViewportSwizzle::NegativeY);
}

namespace {

VkRect2D GetScissorState(const Maxwell& regs, size_t index, u32 up_scale = 1, u32 down_shift = 0) {
    const Maxwell::ScissorTest& src = regs.scissor_test[index];
    return MakeScissor(src.enable != 0, src.min_x, src.max_x, src.min_y, src.max_y,
                       regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft,
                       regs.surface_clip.height, up_scale, down_shift);
}

using ViewportList = std::array<VkViewport, Maxwell::NumViewports>;
using ScissorList = std::array<VkRect2D, Maxwell::NumViewports>;
static_assert(Maxwell::NumViewports == VideoCommon::IR::ViewportsBlock::Count);

ViewportList BlockViewports(const Device& device, const VideoCommon::IR::ViewportsBlock& block,
                            float scale, float depth_offset) {
    ViewportList list;
    if (block.whole_render_area != 0) {
        const VideoCommon::IR::ViewportsBlock::Viewport& src = block.viewports[0];
        const bool upside_down = std::signbit(src.height);
        list.fill(SurfaceClipViewport(static_cast<u32>(src.x),
                                      static_cast<u32>(upside_down ? src.y + src.height : src.y),
                                      static_cast<u32>(src.width),
                                      static_cast<u32>(std::abs(src.height)), upside_down, scale));
        return list;
    }
    for (size_t index = 0; index < list.size(); ++index) {
        list[index] = GetViewportState(device, block, index, scale, depth_offset);
    }
    return list;
}

ViewportList RegisterViewports(const Device& device, const Maxwell& regs, float scale,
                               float depth_offset) {
    ViewportList list;
    if (!regs.viewport_scale_offset_enabled) {
        list.fill(SurfaceClipViewport(
            regs.surface_clip.x, regs.surface_clip.y, regs.surface_clip.width,
            regs.surface_clip.height,
            regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft, scale));
        return list;
    }
    for (size_t index = 0; index < list.size(); ++index) {
        list[index] = GetViewportState(device, regs, index, scale, depth_offset);
    }
    return list;
}

/// The block holds flipped viewports at guest size and the registers are flipped at host size:
/// the two round differently when the resolution is scaled
bool SameViewports(const ViewportList& lhs, const ViewportList& rhs, float scale) {
    if (scale == 1.0f) {
        return std::memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
    }
    const float pixels = scale < 1.0f ? 1.0f : 1.0f / 64.0f;
    const auto close = [pixels](const VkViewport& a, const VkViewport& b) {
        return std::abs(a.x - b.x) <= pixels && std::abs(a.y - b.y) <= pixels &&
               a.width == b.width && a.height == b.height && a.minDepth == b.minDepth &&
               a.maxDepth == b.maxDepth;
    };
    return std::equal(lhs.begin(), lhs.end(), rhs.begin(), close);
}

ScissorList BlockScissors(const VideoCommon::IR::ViewportsBlock& block, u32 up_scale,
                          u32 down_shift) {
    ScissorList list;
    if (block.whole_render_area != 0) {
        const VideoCommon::IR::ViewportsBlock::Scissor& src = block.scissors[0];
        list.fill(SurfaceClipScissor(static_cast<u32>(src.min_x), static_cast<u32>(src.min_y),
                                     static_cast<u32>(src.max_x - src.min_x),
                                     static_cast<u32>(src.max_y - src.min_y), up_scale,
                                     down_shift));
        return list;
    }
    for (size_t index = 0; index < list.size(); ++index) {
        const VideoCommon::IR::ViewportsBlock::Scissor& src = block.scissors[index];
        list[index] = MakeScissor((block.scissor_mask >> index & 1) != 0, src.min_x, src.max_x,
                                  src.min_y, src.max_y, false, 0, up_scale, down_shift);
    }
    return list;
}

ScissorList RegisterScissors(const Maxwell& regs, u32 up_scale, u32 down_shift) {
    ScissorList list;
    if (!regs.viewport_scale_offset_enabled) {
        list.fill(SurfaceClipScissor(regs.surface_clip.x, regs.surface_clip.y,
                                     regs.surface_clip.width, regs.surface_clip.height, up_scale,
                                     down_shift));
        return list;
    }
    for (size_t index = 0; index < list.size(); ++index) {
        list[index] = GetScissorState(regs, index, up_scale, down_shift);
    }
    return list;
}

DrawParams MakeDrawParams(const VideoCommon::IR::DrawArgs& args) {
    DrawParams params{
        .base_instance = args.base_instance,
        .num_instances = args.instance_count,
        .base_vertex = args.indexed != 0 ? static_cast<u32>(args.base_vertex) : args.first,
        .num_vertices = args.count,
        .first_index = args.indexed != 0 ? args.first : 0,
        .is_indexed = args.indexed != 0,
    };
    // 6 triangle vertices per quad, see the other MakeDrawParams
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

DrawParams MakeDrawParams(const MaxwellDrawState& draw_state, u32 num_instances, bool is_indexed) {
    DrawParams params{
        .base_instance = draw_state.base_instance,
        .num_instances = num_instances,
        .base_vertex = is_indexed ? draw_state.base_index : draw_state.vertex_buffer.first,
        .num_vertices = is_indexed ? draw_state.index_buffer.count : draw_state.vertex_buffer.count,
        .first_index = is_indexed ? draw_state.index_buffer.first : 0,
        .is_indexed = is_indexed,
    };
    // 6 triangle vertices per quad, base vertex is part of the index
    // See BindQuadIndexBuffer for more details
    if (draw_state.topology == Maxwell::PrimitiveTopology::Quads) {
        params.num_vertices = (params.num_vertices / 4) * 6;
        params.base_vertex = 0;
        params.is_indexed = true;
    } else if (draw_state.topology == Maxwell::PrimitiveTopology::QuadStrip) {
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
    scheduler.SetQueryCache(query_cache);
    pipeline_cache.SetBeforeBlockingLookup([this] { ReleaseDrawLocks(); });
    MasterSemaphore& master_semaphore = scheduler.GetMasterSemaphore();
    lifetime_manager.BindQueueAtomics(
        VideoCommon::QueueId::Graphics, master_semaphore.CurrentTickPtr(),
        master_semaphore.KnownGpuTickPtr(), [&master_semaphore]() -> u64 {
            master_semaphore.Refresh();
            return master_semaphore.KnownGpuTick();
        });
    texture_cache.SetLifetimeManager(&lifetime_manager);
    buffer_cache.SetLifetimeManager(&lifetime_manager);
    fence_manager.SetLifetimeManager(&lifetime_manager);
    texture_cache.SetCoherenceManager(&coherence_manager, coherence_mode);
    query_cache.SetCoherenceManager(&coherence_manager);
    if (coherence_mode != VideoCommon::Coherence::ManagerMode::Off) {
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
void RasterizerVulkan::PrepareDraw(bool is_indexed, DrawArguments arguments, Func&& draw_func) {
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
    FlushWork();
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
        const Tegra::Engines::DrawManager::State& draw = maxwell3d->draw_manager->GetDrawState();
        u32 count = draw.draw_indexed ? draw.index_buffer.count : draw.vertex_buffer.count;
        bool has_depth = maxwell3d->regs.zeta_enable != 0;
        if (ir_draw != nullptr) {
            count = ir_draw->command.args.count;
            has_depth =
                ir_draw->targets->depth_format != VideoCore::Surface::PixelFormat::Invalid;
        }
        const bool is_3d_or_large_draw = has_depth || is_indirect_draw || count > 6;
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
        std::lock(buffer_cache.mutex, texture_cache.mutex);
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
    bool count_samples = maxwell3d->regs.zpass_pixel_count_enable != 0;
    pipeline->SetBlocks(ir_draw);
    if (ir_draw != nullptr) {
        count_samples = ir_draw->raster->count_samples != 0;
    }
    // Update the guest counter state before Configure opens the draw's render pass.
    // Host queries begin/end within that pass and accumulate across pass boundaries.
    query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64, count_samples);
    if (pipeline->WritesStorage() || maxwell3d->regs.transform_feedback_enabled != 0) {
        OrderStorageWrites();
        has_storage_writes = true;
    }
    const bool can_keep_bindings = arguments == DrawArguments::Registers;
    if (!can_keep_bindings || !ConfigureFromLastDraw(pipeline, is_indexed)) {
        pipeline->Configure(is_indexed);
    }
    image_write_stages |= pipeline->ImageWriteStages();

    if (ir_draw != nullptr) {
        UpdateDynamicStates(*ir_draw);
    } else
    {
        UpdateDynamicStates();
    }

    HandleTransformFeedback();
    draw_func(pipeline);
    buffer_cache.CopySparseWrites();
    // Marking an aliased render target written changes the descriptor epoch
    last_draw_bindings = can_keep_bindings && CanKeepBindingsOf(pipeline)
                             ? CurrentDrawBindings(pipeline, is_indexed)
                             : DrawBindings{};
    last_draw_buffer_generation = maxwell3d->BufferGeneration();
    maxwell3d->ClearBufferChanges();

    u32 color_mask = 0;
    bool writes_depth;
    if (ir_draw != nullptr) {
        color_mask = ir_draw->blend->written_outputs;
        writes_depth = ir_draw->depth_stencil->depth_write != 0 ||
                       ir_draw->depth_stencil->stencil_test != 0;
    } else
    {
        const Tegra::Engines::Maxwell3D::Regs& regs = maxwell3d->regs;
        for (size_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
            const Maxwell::ColorMask& mask = regs.color_mask[regs.color_mask_common ? 0 : index];
            if (mask.R || mask.G || mask.B || mask.A) {
                color_mask |= 1U << index;
            }
        }
        writes_depth = regs.depth_write_enabled != 0 || regs.stencil_enable != 0;
    }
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

void RasterizerVulkan::ChangeMemoryEpoch() {
    memory_epoch.fetch_add(1, std::memory_order_relaxed);
}

RasterizerVulkan::DrawBindings RasterizerVulkan::CurrentDrawBindings(
    const GraphicsPipeline* pipeline, bool is_indexed) const {
    return DrawBindings{
        .pipeline = pipeline,
        .maxwell3d = maxwell3d,
        .state_generation = maxwell3d->DrawStateGeneration(),
        .record_epoch = scheduler.RecordEpoch(),
        .descriptor_epoch = texture_cache.GraphicsDescriptorEpoch(),
        .deleted_buffers_epoch = buffer_cache.DeletedBuffersEpoch(),
        .gpu_write_epoch = buffer_cache.GpuWriteEpoch(),
        .memory_epoch = memory_epoch.load(std::memory_order_relaxed),
        .topology = maxwell3d->draw_manager->GetDrawState().topology,
        .is_indexed = is_indexed,
    };
}

bool RasterizerVulkan::CanKeepBindingsOf(const GraphicsPipeline* pipeline) const {
    // Quads draw through an index buffer made from the draw range, inline indices are data
    const Tegra::Engines::DrawManager::State& draw_state = maxwell3d->draw_manager->GetDrawState();
    const bool is_quads = draw_state.topology == Maxwell::PrimitiveTopology::Quads ||
                          draw_state.topology == Maxwell::PrimitiveTopology::QuadStrip;
    return pipeline->HasReusableBindings() && !buffer_cache.HasSparseBindings() &&
           texture_cache.GraphicsDescriptorEpoch() != 0 && !is_quads &&
           draw_state.inline_index_draw_indexes.empty();
}

bool RasterizerVulkan::ConfigureFromLastDraw(GraphicsPipeline* pipeline, bool is_indexed) {
    if (!CanKeepBindingsOf(pipeline) ||
        CurrentDrawBindings(pipeline, is_indexed) != last_draw_bindings) {
        return false;
    }
    // Unreported guest writes are seen at the next acquire or command list end. One that lands
    // between two draws with neither in between races the GPU on hardware too.
    if (maxwell3d->BufferGeneration() == last_draw_buffer_generation) {
        return pipeline->ConfigureReused(is_indexed);
    }
    return pipeline->ConfigureKeptBuffers(is_indexed);
}

void RasterizerVulkan::TakeBlockChanges() {
    if (!VideoCommon::IR::UseBlocks()) {
        return;
    }
    if (VideoCommon::IR::MaxwellFrontend* const ir = maxwell3d->draw_manager->IrFrontend()) {
        if (ir->HasChanges()) {
            StateTracker::AddChanges(*maxwell3d, ir->TakeChanges(), pipeline_cache.DynamicGroups());
        }
    }
}

void RasterizerVulkan::SetDrawBlocks(const VideoCommon::IR::DrawBlocks* blocks) {
    // Direct draws of a channel come in long runs and share one DrawBlocks
    if (ir_draw == blocks) [[likely]] {
        return;
    }
    ir_draw = blocks;
    buffer_cache.ir_draw = blocks;
    texture_cache.ir_draw = blocks;
    pipeline_cache.ir_draw = blocks;
}

void RasterizerVulkan::Draw(bool is_indexed, u32 instance_count) {
    vtg_instance_count = instance_count;
    TakeBlockChanges();
    if (VideoCommon::IR::UseBlocks()) {
        if (VideoCommon::IR::MaxwellFrontend* const ir = maxwell3d->draw_manager->IrFrontend()) {
            SetDrawBlocks(ir->TakeDraw());
        }
        if (ir_draw != nullptr &&
            VideoCommon::IR::GetMode() == VideoCommon::IR::Mode::Verify) [[unlikely]] {
            VerifyBlocks(*ir_draw);
        }
    }
    PrepareDraw(is_indexed, DrawArguments::Registers,
                [this, is_indexed, instance_count](const GraphicsPipeline* pipeline) {
        if (pipeline->IsVtgAsCompute()) {
            DrawVtgAsCompute(pipeline);
            return;
        }
        const Tegra::Engines::DrawManager::State& draw_state = maxwell3d->draw_manager->GetDrawState();
        const u32 num_instances{instance_count};
        const DrawParams draw_params{ir_draw != nullptr
                                         ? MakeDrawParams(ir_draw->command.args)
                                         : MakeDrawParams(draw_state, num_instances, is_indexed)};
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
    SetDrawBlocks(nullptr);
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
    PrepareDraw(params.is_indexed, DrawArguments::Indirect,
                [this, &params](const GraphicsPipeline* pipeline) {
        if (pipeline->IsVtgAsCompute()) {
            // Only draws whose stages took their arguments from GPU memory are drawn here. A
            // pipeline that became ready after the arguments were checked has no counts.
            if (pipeline->VtgIndirectDraw()) {
                DrawVtgAsCompute(pipeline);
            }
            return;
        }
        const std::pair<Buffer*, u32> indirect_buffer = buffer_cache.GetDrawIndirectBuffer();
        Buffer* const buffer = indirect_buffer.first;
        const u32 offset = indirect_buffer.second;
        if (params.is_byte_count) {
            scheduler.Record([pipeline, buffer_obj = buffer->Handle(), offset,
                              stride = params.stride](vk::CommandBuffer cmdbuf) {
                if (!pipeline->IsBuilt()) {
                    return;
                }
                cmdbuf.DrawIndirectByteCountEXT(1, 0, buffer_obj, offset, 0,
                                                static_cast<u32>(stride));
            });
            return;
        }
        if (params.include_count) {
            const std::pair<Buffer*, u32> count = buffer_cache.GetDrawIndirectCount();
            Buffer* const draw_buffer = count.first;
            const u32 offset_base = count.second;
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
                                            static_cast<u32>(params.max_draw_counts),
                                            static_cast<u32>(params.stride));
                scheduler.Record([pipeline, converted, converted_offset,
                                  draws = static_cast<u32>(params.max_draw_counts)](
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
                        static_cast<u32>(params.max_draw_counts), static_cast<u32>(params.stride));
                } else {
                    cmdbuf.DrawIndirectCount(buffer_obj, offset, draw_buffer_obj, offset_base,
                                             static_cast<u32>(params.max_draw_counts),
                                             static_cast<u32>(params.stride));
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
                                           static_cast<u32>(params.max_draw_counts),
                                           static_cast<u32>(params.stride));
            } else {
                cmdbuf.DrawIndirect(buffer_obj, offset, static_cast<u32>(params.max_draw_counts),
                                    static_cast<u32>(params.stride));
            }
        });
    });
    buffer_cache.SetDrawIndirect(nullptr);
    vtg_indirect = false;
    return true;
}

void RasterizerVulkan::DrawTexture() {
    TakeBlockChanges();
    SetDrawBlocks(nullptr);
    SCOPE_EXIT {
        gpu.TickWork();
    };
    FlushWork();

    query_cache.NotifySegment(true);

    std::scoped_lock l{texture_cache.mutex};
    texture_cache.SynchronizeGraphicsDescriptors();
    texture_cache.UpdateRenderTargets(false);

    UpdateDynamicStates();

    query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64,
                              maxwell3d->regs.zpass_pixel_count_enable);
    const Tegra::Engines::DrawManager::DrawTextureState& draw_texture_state = maxwell3d->draw_manager->GetDrawTextureState();
    Sampler* const sampler = texture_cache.GetGraphicsSampler(draw_texture_state.src_sampler);
    const ImageView& texture = texture_cache.GetImageView(draw_texture_state.src_texture);
    const Framebuffer* framebuffer = texture_cache.GetFramebuffer();

    const bool src_rescaling = texture_cache.IsRescaling() && texture.IsRescaled();
    const bool dst_rescaling = texture_cache.IsRescaling() && framebuffer->IsRescaled();

    const auto ScaleSrc = [&](auto dim_f) -> s32 {
        s32 dim = static_cast<s32>(dim_f);
        return src_rescaling ? videoSettings.resolution_info.ScaleUp(dim) : dim;
    };

    const auto ScaleDst = [&](auto dim_f) -> s32 {
        s32 dim = static_cast<s32>(dim_f);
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
    Extent3D src_size = {static_cast<u32>(ScaleSrc(texture.size.width)),
                         static_cast<u32>(ScaleSrc(texture.size.height)), texture.size.depth};
    // DrawTexture follows the same scissor selection and scaling as a regular draw.
    const Tegra::Engines::Maxwell3D::Regs& regs = maxwell3d->regs;
    const u32 up_scale = dst_rescaling ? videoSettings.resolution_info.up_scale : 1U;
    const u32 down_shift = dst_rescaling ? videoSettings.resolution_info.down_shift : 0U;
    std::optional<VkRect2D> scissor;
    if (!regs.viewport_scale_offset_enabled) {
        scissor = SurfaceClipScissor(regs.surface_clip.x, regs.surface_clip.y,
                                     regs.surface_clip.width, regs.surface_clip.height,
                                     up_scale, down_shift);
    } else if (regs.scissor_test[0].enable) {
        const Maxwell::ScissorTest& guest_scissor = regs.scissor_test[0];
        // Reject empty or reversed bounds before GetScissorState converts the extent to u32.
        if (guest_scissor.max_x <= guest_scissor.min_x ||
            guest_scissor.max_y <= guest_scissor.min_y) {
            scissor = VkRect2D{};
        } else {
            scissor = GetScissorState(regs, 0, up_scale, down_shift);
        }
    }
    blit_image.BlitColor(framebuffer, texture.RenderTarget(), texture.ImageHandle(),
                         sampler->Handle(), dst_region, src_region, src_size, scissor);
    texture_cache.MarkRenderTargetsWritten(~0U, false);
}

void RasterizerVulkan::Clear(u32 layer_count) {
    TakeBlockChanges();
    SetDrawBlocks(nullptr);
    FlushWork();
    gpu_memory->FlushCaching();

    query_cache.NotifySegment(true);
    query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64,
                              maxwell3d->regs.zpass_pixel_count_enable);

    Tegra::Engines::Maxwell3D::Regs& regs = maxwell3d->regs;
    const bool use_color = regs.clear_surface.R || regs.clear_surface.G || regs.clear_surface.B ||
                           regs.clear_surface.A;
    const bool use_depth = regs.clear_surface.Z;
    const bool use_stencil = regs.clear_surface.S;
    if (!use_color && !use_depth && !use_stencil) {
        return;
    }

    std::scoped_lock lock{texture_cache.mutex};
    // After the clear has opened its render pass
    SCOPE_EXIT {
        texture_cache.MarkRenderTargetsWritten(~0U, true);
    };
    texture_cache.UpdateRenderTargets(true, layer_count);
    const Framebuffer* framebuffer = texture_cache.GetFramebuffer();
    const VkExtent2D render_area = framebuffer->RenderArea();
    const u32 color_write_mask = use_color ? (1U << regs.clear_surface.RT) : 0;
    const u32 color_scratch_mask = framebuffer->ColorScratchMask(color_write_mask);
    u32 up_scale = 1;
    u32 down_shift = 0;
    if (texture_cache.IsRescaling()) {
        up_scale = videoSettings.resolution_info.up_scale;
        down_shift = videoSettings.resolution_info.down_shift;
    }
    UpdateViewportsState(regs);

    VkRect2D default_scissor;
    default_scissor.offset.x = 0;
    default_scissor.offset.y = 0;
    default_scissor.extent.width = std::numeric_limits<s32>::max();
    default_scissor.extent.height = std::numeric_limits<s32>::max();

    VkClearRect clear_rect{
        .rect = regs.clear_control.use_scissor ? GetScissorState(regs, 0, up_scale, down_shift)
                                               : default_scissor,
        .baseArrayLayer = regs.clear_surface.layer,
        .layerCount = layer_count,
    };
    if (clear_rect.rect.extent.width == 0 || clear_rect.rect.extent.height == 0) {
        return;
    }
    clear_rect.rect.extent = VkExtent2D{
        .width = std::min(clear_rect.rect.extent.width, render_area.width),
        .height = std::min(clear_rect.rect.extent.height, render_area.height),
    };

    const bool clears_whole_pass =
        clear_rect.rect.offset.x == 0 && clear_rect.rect.offset.y == 0 &&
        clear_rect.rect.extent.width == render_area.width &&
        clear_rect.rect.extent.height == render_area.height && clear_rect.baseArrayLayer == 0 &&
        clear_rect.layerCount >= framebuffer->Layers();

    const u32 color_attachment = regs.clear_surface.RT;
    if (use_color && framebuffer->HasAspectColorBit(color_attachment)) {
        const VideoCore::Surface::PixelFormat format =
            VideoCore::Surface::PixelFormatFromRenderTargetFormat(regs.rt[color_attachment].format);
        bool is_integer = IsPixelFormatInteger(format);
        bool is_signed = IsPixelFormatSignedInteger(format);
        size_t int_size = PixelComponentSizeBitsInteger(format);
        VkClearValue clear_value{};
        if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK || !is_integer) {
            // Clear registers contain raw float/int/uint bits selected by the target format.
            // Copying the words also preserves integer values whose float view is a NaN.
            std::memcpy(clear_value.color.float32, regs.clear_color.data(),
                        regs.clear_color.size() * sizeof(f32));
        } else {
            // For an integer target the clear registers hold the integer's bits: each channel
            // keeps its low bits, sign-extended for a signed format
            for (size_t i = 0; i < 4; i++) {
                size_t bits = int_size == 0 ? 32 : int_size;
                if (format == VideoCore::Surface::PixelFormat::A2B10G10R10_UINT && i == 3) {
                    bits = 2;
                }
                const u32 raw = std::bit_cast<u32>(regs.clear_color[i]);
                const u32 mask = bits >= 32 ? ~u32{0} : (u32{1} << bits) - 1;
                if (!is_signed) {
                    clear_value.color.uint32[i] = raw & mask;
                } else {
                    const u32 sign = bits >= 32 ? 0 : u32{1} << (bits - 1);
                    clear_value.color.int32[i] = static_cast<s32>(((raw & mask) ^ sign) - sign);
                }
            }
        }

        // MoltenVK's native attachment clears can round large 32-bit integers.
        // The typed shader clear preserves their exact values, including full clears.
        const bool integer_shader_clear =
            device.GetDriverID() == VK_DRIVER_ID_MOLTENVK && is_integer;
        if (regs.clear_surface.R && regs.clear_surface.G && regs.clear_surface.B &&
            regs.clear_surface.A && !integer_shader_clear) {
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
            u8 color_mask = static_cast<u8>(regs.clear_surface.R | regs.clear_surface.G << 1 |
                                            regs.clear_surface.B << 2 | regs.clear_surface.A << 3);
            Region2D dst_region = {
                Offset2D{.x = clear_rect.rect.offset.x, .y = clear_rect.rect.offset.y},
                Offset2D{.x = clear_rect.rect.offset.x +
                              static_cast<s32>(clear_rect.rect.extent.width),
                         .y = clear_rect.rect.offset.y +
                              static_cast<s32>(clear_rect.rect.extent.height)}};
            if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
                for (u32 layer = 0; layer < clear_rect.layerCount; ++layer) {
                    const Framebuffer* clear_framebuffer = texture_cache.GetClearFramebuffer(
                        color_attachment, clear_rect.baseArrayLayer + layer);
                    blit_image.ClearColor(clear_framebuffer, color_mask, clear_value.color, format,
                                          dst_region);
                }
                // The framebuffer slot storage can grow while creating the helper framebuffer.
                framebuffer = texture_cache.GetFramebuffer();
            } else {
                blit_image.ClearColor(framebuffer, color_mask, regs.clear_color, dst_region);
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

    if (use_stencil && framebuffer->HasAspectStencilBit() && regs.stencil_front_mask != 0xFF &&
        regs.stencil_front_mask != 0) {
        Region2D dst_region = {
            Offset2D{.x = clear_rect.rect.offset.x, .y = clear_rect.rect.offset.y},
            Offset2D{.x = clear_rect.rect.offset.x + static_cast<s32>(clear_rect.rect.extent.width),
                     .y = clear_rect.rect.offset.y +
                          static_cast<s32>(clear_rect.rect.extent.height)}};
        if (device.GetDriverID() == VK_DRIVER_ID_MOLTENVK) {
            for (u32 layer = 0; layer < clear_rect.layerCount; ++layer) {
                const Framebuffer* clear_framebuffer = texture_cache.GetClearFramebuffer(
                    Maxwell::NumRenderTargets, clear_rect.baseArrayLayer + layer);
                blit_image.ClearDepthStencil(clear_framebuffer, use_depth, regs.clear_depth,
                                             static_cast<u8>(regs.stencil_front_mask),
                                             regs.clear_stencil, regs.stencil_front_func_mask,
                                             dst_region);
            }
        } else {
            blit_image.ClearDepthStencil(
                framebuffer, use_depth, regs.clear_depth, static_cast<u8>(regs.stencil_front_mask),
                regs.clear_stencil, regs.stencil_front_func_mask, dst_region);
        }
    } else {
        VkClearValue clear_value{};
        clear_value.depthStencil.depth = regs.clear_depth;
        clear_value.depthStencil.stencil = regs.clear_stencil;
        u32 clear_bits = 0;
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
        scheduler.Record([clear_depth = regs.clear_depth, clear_stencil = regs.clear_stencil,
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

void RasterizerVulkan::DispatchCompute() {
    FlushWork();
    gpu_memory->FlushCaching();

    ComputePipeline* const pipeline{pipeline_cache.CurrentComputePipeline()};
    if (!pipeline) {
        return;
    }
    if (!pipeline->IsBuilt()) {
        // Flush prior GPU work before recording the wait command on VulkanWorker so
        // earlier draws, queries, readbacks, and fences are not trapped behind compilation.
        ReleaseDrawLocks();
        scheduler.Flush();
    }
    OrderStorageWrites();
    std::scoped_lock lock{texture_cache.mutex, buffer_cache.mutex};
    pipeline->Configure(*kepler_compute, *gpu_memory, scheduler, buffer_cache, texture_cache);
    if (pipeline->WritesImages()) {
        image_write_stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    SCOPE_EXIT {
        buffer_cache.CopySparseWrites();
    };

    const auto update_images_written_by_buffers = [this] {
        buffer_cache.ForEachWrittenComputeStorageBuffer(
            [this](auto& buffer, u32 offset, DAddr address, u32 size) {
                texture_cache.UpdateImagesFromBuffer(address, size, buffer.Handle(), offset);
            });
    };

    const Tegra::Engines::KeplerCompute::LaunchParams& qmd{kepler_compute->launch_description};
    std::optional<GPUVAddr> indirect_address = kepler_compute->GetIndirectComputeAddress();
    if (indirect_address) {
        static constexpr VideoCommon::ObtainBufferSynchronize sync_info = VideoCommon::ObtainBufferSynchronize::FullSynchronize;
        // The parameters are only read, what the GPU wrote there still has to reach the guest
        const VideoCommon::ObtainBufferOperation post_op = VideoCommon::ObtainBufferOperation::DoNothing;
        const auto [buffer, offset] =
            buffer_cache.ObtainBuffer(*indirect_address, 12, sync_info, post_op);
        // The dispatch reads its parameters later in this command buffer. An upload reordered
        // before it would replace parameters an earlier shader wrote.
        buffer->MarkUsage(offset, 12);
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([pipeline, indirect_buffer = buffer->Handle(),
                          indirect_offset = offset](vk::CommandBuffer cmdbuf) {
            if (pipeline->HasBuildFailed()) {
                return;
            }
            cmdbuf.DispatchIndirect(indirect_buffer, indirect_offset);
            Scheduler::ComputeMemoryBarrier(cmdbuf);
        });
        pipeline->FinishRuntimeImageWrites(scheduler, texture_cache);
        update_images_written_by_buffers();
        return;
    }
    const std::array<u32, 3> dim{qmd.grid_dim_x, qmd.grid_dim_y, qmd.grid_dim_z};
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([pipeline, dim](vk::CommandBuffer cmdbuf) {
        if (pipeline->HasBuildFailed()) {
            return;
        }
        cmdbuf.Dispatch(dim[0], dim[1], dim[2]);
        Scheduler::ComputeMemoryBarrier(cmdbuf);
    });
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

void RasterizerVulkan::Query(GPUVAddr gpu_addr, VideoCommon::QueryType type,
                             VideoCommon::QueryPropertiesFlags flags, u32 payload, u32 subreport) {
    query_cache.CounterReport(gpu_addr, type, flags, payload, subreport);
}

void RasterizerVulkan::BindGraphicsUniformBuffer(size_t stage, u32 index, GPUVAddr gpu_addr,
                                                 u32 size) {
    buffer_cache.BindGraphicsUniformBuffer(stage, index, gpu_addr, size);
}

void Vulkan::RasterizerVulkan::DisableGraphicsUniformBuffer(size_t stage, u32 index) {
    buffer_cache.DisableGraphicsUniformBuffer(stage, index);
}

bool RasterizerVulkan::PrefetchUniform(size_t stage, u32 index, DAddr device_addr, u32 max_size,
                                       VideoCommon::UniformPrefetch& prefetch) {
    return buffer_cache.PrefetchUniform(stage, index, device_addr, max_size, prefetch);
}

u64 RasterizerVulkan::UniformPrefetchPosition() {
    return buffer_cache.UniformPrefetchPosition();
}

void RasterizerVulkan::ApplyUniformPrefetch(size_t stage, u32 index,
                                            const VideoCommon::UniformPrefetch& prefetch) {
    buffer_cache.ApplyUniformPrefetch(stage, index, prefetch);
}

void RasterizerVulkan::ResetUniformPrefetch(u64 position) {
    buffer_cache.ResetUniformPrefetch(position);
}

void RasterizerVulkan::FlushAll() {}

void RasterizerVulkan::FlushRegion(DAddr addr, u64 size, VideoCommon::CacheType which) {
    FlushRegionImpl(addr, size, which, false);
}

void RasterizerVulkan::FlushNativeRegion(DAddr addr, u64 size) {
    FlushRegionImpl(addr, size, VideoCommon::CacheType::All, true);
}

void RasterizerVulkan::FlushRegionImpl(DAddr addr, u64 size, VideoCommon::CacheType which,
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

bool RasterizerVulkan::MayFlushSharedPage(DAddr addr, u64 size) {
    return buffer_cache.MayHaveGpuWrites(addr, size) ||
           texture_cache.MayHaveUnpublishedReadImage(addr, size);
}

bool RasterizerVulkan::MayHaveComputeWrites(DAddr addr, u64 size) {
    return coherence_manager.MayHaveComputeWrites(addr, size);
}

u64 RasterizerVulkan::ComputeWriteEpoch() {
    return coherence_manager.ComputeWriteEpoch();
}

bool RasterizerVulkan::AwaitsProtectedDownload(DAddr addr, u64 size) {
    return ((!Settings::IsReadbackWaitSkipped() || buffer_cache.HasReadCachedProtectedDownloads()) &&
            buffer_cache.AwaitsProtectedDownload(addr, size)) ||
           query_cache.AwaitsProtectedResult(addr, size);
}

bool RasterizerVulkan::AwaitsProtectedBufferDownload(DAddr addr, u64 size) {
    return coherence_manager.AwaitsProtectedBufferOrImageDownload(addr, size);
}

bool RasterizerVulkan::HasReadCachedProtectedDownloads() const {
    return buffer_cache.HasReadCachedProtectedDownloads() ||
           texture_cache.HasReadCachedProtectedDownloads();
}

void RasterizerVulkan::WaitProtectedBufferDownloads(DAddr addr, u64 size) {
    buffer_cache.WaitProtectedDownload(addr, size);
    texture_cache.WaitProtectedDownload(addr, size);
}

bool RasterizerVulkan::HasPendingResult(DAddr addr, u64 size) {
    return query_cache.AwaitsProtectedResult(addr, size) && query_cache.HasPendingResult(addr, size);
}

void RasterizerVulkan::GpuWrittenResults(DAddr addr, u64 size,
                                         std::vector<std::pair<DAddr, u64>>& ranges) {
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
        std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
        pending = buffer_cache.HasUncommittedFlushes() || texture_cache.HasUncommittedFlushes();
    }
    if (pending) {
        fence_manager.SignalReference();
    }
    std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
    return !texture_cache.HasUnprotectedDownloads() && !buffer_cache.HasUnprotectedDownloads();
}

VideoCore::SharedPageAccess RasterizerVulkan::ObserveSharedPage(DAddr addr, u64 size) {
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

bool RasterizerVulkan::MustFlushRegion(DAddr addr, u64 size, VideoCommon::CacheType which) {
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

RasterizerDownloadArea RasterizerVulkan::GetFlushArea(DAddr addr, u64 size) {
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

void RasterizerVulkan::InvalidateRegion(DAddr addr, u64 size, VideoCommon::CacheType which) {
    if (addr == 0 || size == 0) {
        return;
    }
    SCOPE_EXIT {
        ChangeMemoryEpoch();
    };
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
        for (const auto& [addr, size] : sequences) {
            texture_cache.WriteMemory(addr, size);
        }
    }
    {
        std::scoped_lock lock{buffer_cache.mutex};
        for (const auto& [addr, size] : sequences) {
            buffer_cache.EngineWriteMemory(addr, size);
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
    // Kept draws bind the uploaded constant buffers again, but read the other caches as they were
    const VideoCommon::CacheType kept_caches = VideoCommon::CacheType::TextureCache | VideoCommon::CacheType::QueryCache;
    if (!const_buffer_uploads || True(caches & kept_caches)) {
        ChangeMemoryEpoch();
    }
}

void RasterizerVulkan::WaitInPlaceReads(DAddr addr, u64 size) {
    // Kept descriptors read a buffer in place again without binding it, in later ticks than its
    // hold: wait for all the work recorded so far, once for the range
    bool waited = false;
    u64 waited_tick{};
    buffer_cache.WaitInPlaceReads(addr, size, [&](u64 hold_tick) {
        if (waited && hold_tick <= waited_tick) {
            return;
        }
        waited = true;
        waited_tick = scheduler.CurrentTick();
        WaitInPlaceTick(waited_tick);
    });
}

void RasterizerVulkan::WaitInPlaceTick(u64 tick) {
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

bool RasterizerVulkan::RequestInPlaceSubmit(u64 tick) {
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
    u64 tick;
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

bool RasterizerVulkan::OnCPUWrite(DAddr addr, u64 size) {
    if (addr == 0 || size == 0) {
        return false;
    }
    SCOPE_EXIT {
        ChangeMemoryEpoch();
    };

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
    return false;
}

bool RasterizerVulkan::IsCachedOnlyForQueryResults(DAddr addr, u64 size) const {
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

bool RasterizerVulkan::IsReadCachedOnlyForQueryResults(DAddr addr, u64 size) const {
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
    ChangeMemoryEpoch();
}

void RasterizerVulkan::OnCacheInvalidation(DAddr addr, u64 size) {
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
    ChangeMemoryEpoch();
}

u64 RasterizerVulkan::OnCacheInvalidationAhead(DAddr addr, u64 size) {
    if (addr == 0 || size == 0) {
        return 0;
    }
    u64 invalidated = 0;
    {
        // Checks GPU writes and invalidates under one lock: a draw can not mark the range
        // GPU-modified in between
        std::scoped_lock lock{buffer_cache.mutex};
        invalidated = buffer_cache.WriteMemoryAhead(addr, size);
    }
    if (invalidated != 0) {
        ChangeMemoryEpoch();
    }
    return invalidated;
}

void RasterizerVulkan::OnCoarseCacheInvalidation(DAddr addr, u64 size) {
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
    ChangeMemoryEpoch();
}

void RasterizerVulkan::InvalidateGPUCache() {
    gpu.InvalidateGPUCache();
}

void RasterizerVulkan::UnmapMemory(DAddr addr, u64 size) {
    {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.UnmapMemory(addr, size);
    }
    {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.WriteMemory(addr, size);
    }
    pipeline_cache.OnCacheInvalidation(addr, size);
    ChangeMemoryEpoch();
}

void RasterizerVulkan::ModifyGPUMemory(size_t as_id, GPUVAddr addr, u64 size, bool preserve_contents) {
    {
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.UnmapGPUMemory(as_id, addr, size, preserve_contents);
    }
    ChangeMemoryEpoch();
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

void RasterizerVulkan::SignalSyncPoint(u32 value) {
    fence_manager.SignalSyncPoint(value);
}

void RasterizerVulkan::SignalSyncPointPassedAtDecode(u32 value) {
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
    query_cache.NotifyWFI();

    scheduler.RequestOutsideRenderPassOperationContext();
    // Ending a render pass publishes its attachments, and dispatches, copies and uploads publish
    // what they write. Only storage writes of graphics shaders are left to publish. Without any,
    // the wait still orders earlier reads before later storage writes: the next ones do it.
    if (has_storage_writes) {
        IdleBarrier();
    } else {
        owes_idle_barrier = true;
    }
    fence_manager.SignalOrdering();
}

void RasterizerVulkan::OrderStorageWrites() {
    if (owes_idle_barrier) {
        scheduler.RequestOutsideRenderPassOperationContext();
        IdleBarrier();
    }
}

void RasterizerVulkan::IdleBarrier() {
    has_storage_writes = false;
    owes_idle_barrier = false;
    // Everything but wait pixel operations. This intentionally includes FRAGMENT_SHADER_BIT because
    // fragment shaders can still write storage buffers.
    VkPipelineStageFlags flags =
        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
        VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
        VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (device.IsExtTransformFeedbackSupported()) {
        flags |= VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT;
    }

    scheduler.Record([flags](vk::CommandBuffer cmdbuf) {
        // WFI must publish prior writes, not just order execution. In particular, compute
        // output may become a vertex buffer or an indirect draw argument after this point.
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
    // Ending the render pass already makes color/depth attachment writes visible.
    scheduler.RequestOutsideRenderPassOperationContext();

    if (image_write_stages == 0) {
        return;
    }

    // Naming the tessellation and geometry stages needs their device features, so use the
    // generic graphics stage for the readers.
    static constexpr VkPipelineStageFlags SHADER_STAGES =
        VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    static constexpr VkMemoryBarrier IMAGE_WRITE_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };

    const VkPipelineStageFlags src_stages = image_write_stages;
    image_write_stages = 0;
    scheduler.Record([src_stages](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(src_stages, SHADER_STAGES, 0, IMAGE_WRITE_BARRIER);
    });
}

bool RasterizerVulkan::TakesIrBlocks() const {
    return VideoCommon::IR::UseBlocks();
}

void RasterizerVulkan::TiledCacheBarrier() {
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
    if (coherence_mode != VideoCommon::Coherence::ManagerMode::Off) [[unlikely]] {
        coherence_manager.OnFrame();
    }
    VideoCommon::IR::OnFrame();
    pipeline_cache.RecordDiagnosticFrame();
    draw_counter = 0;
    if (lifetime_manager.GetStats().pending_objects != 0) {
        lifetime_manager.RefreshTimelines();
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
    gpu_memory->FlushCaching();
    if (query_cache.AccelerateHostConditionalRendering()) {
        return true;
    }
    // Let the guest render condition resolve through the normal fallback when
    // the host cannot execute it directly.
    return false;
}

bool RasterizerVulkan::TryFlushQueryResults(DAddr addr, u64 size) {
    return query_cache.TryWriteResults(addr, size);
}

bool RasterizerVulkan::AccelerateSurfaceCopy(const Tegra::Engines::Fermi2D::Surface& src,
                                             const Tegra::Engines::Fermi2D::Surface& dst,
                                             const Tegra::Engines::Fermi2D::Config& copy_config) {
    std::scoped_lock lock{texture_cache.mutex};
    return texture_cache.BlitImage(dst, src, copy_config);
}

Tegra::Engines::AccelerateDMAInterface& RasterizerVulkan::AccessAccelerateDMA() {
    return accelerate_dma;
}

void RasterizerVulkan::AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                                std::span<const u8> memory) {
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
        texture_cache.WriteMemory(*cpu_addr, copy_size);
    }
    pipeline_cache.InvalidateRegion(*cpu_addr, copy_size);
    query_cache.InvalidateRegion(*cpu_addr, copy_size);
    ChangeMemoryEpoch();
}

std::optional<FramebufferTextureInfo> RasterizerVulkan::AccelerateDisplay(
    const Tegra::FramebufferConfig& config, DAddr framebuffer_addr, u32 pixel_stride) {
    if (!framebuffer_addr) {
        return {};
    }
    std::scoped_lock lock{texture_cache.mutex};
    const auto [image_view, scaled] =
        texture_cache.TryFindFramebufferImageView(config, framebuffer_addr);
    if (!image_view) {
        return {};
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

void RasterizerVulkan::LoadDiskResources(u64 title_id, std::stop_token stop_loading,
                                         const VideoCore::DiskResourceLoadCallback& callback, std::string_view content_identity, [[maybe_unused]] std::string_view game_path, std::string_view game_context, VideoCore::ShaderImportRequest* import) {
    pipeline_cache.LoadDiskResources(title_id, stop_loading, callback, content_identity, game_path, game_context, import);
}

void RasterizerVulkan::FlushWork() {
#ifdef ANDROID
    static constexpr u32 DRAWS_TO_DISPATCH = 1024;
#else
    static constexpr u32 DRAWS_TO_DISPATCH = 4096;
#endif // ANDROID

    static constexpr u32 DRAWS_TO_SUBMIT_BETWEEN_PASSES = 64;

    // Tile-based GPUs process a pass's geometry before its pixels, so long passes that are
    // cheap to split (shadow maps and other small targets) are submitted in pieces.
    static constexpr u32 DRAWS_TO_SUBMIT_CHEAP_PASS = 128;
    static constexpr u64 CHEAP_PASS_MAX_SPLIT_COST = 300'000;

    // Submit the passes already recorded when the guest moves to other render targets, so the
    // host GPU works on them while the next ones are recorded. No render pass is split.
    if (draw_counter >= DRAWS_TO_SUBMIT_BETWEEN_PASSES &&
        maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets]) {
        scheduler.Flush();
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
        // Batch opportunistic worker handoffs. Explicit guest flushes/waits
        // and the periodic driver submission below retain their original cadence.
        // Not urgent: a busy or spinning worker takes each chunk at once, a sleeping one is
        // woken only once two wait.
        if ((draw_counter & 31) == 31) {
            scheduler.DispatchWork(false);
        }
        return;
    }
    // Otherwise (every certain number of draws) flush execution.
    // This submits commands to the Vulkan driver.
    scheduler.Flush();
    draw_counter = 0;
}

AccelerateDMA::AccelerateDMA(BufferCache& buffer_cache_, TextureCache& texture_cache_,
                             Scheduler& scheduler_)
    : buffer_cache{buffer_cache_}, texture_cache{texture_cache_}, scheduler{scheduler_} {}

bool AccelerateDMA::BufferClear(GPUVAddr src_address, u64 amount, u32 value) {
    {
        // MaxwellDMA writes the cleared words with WriteBlockUnsafe either way
        std::scoped_lock lock{texture_cache.mutex};
        texture_cache.NotifyUnsafeWrite(src_address, amount * sizeof(u32),
                                        VideoCommon::NULL_IMAGE_ID, true);
    }
    std::scoped_lock lock{buffer_cache.mutex};
    return buffer_cache.DMAClear(src_address, amount, value);
}

bool AccelerateDMA::BufferCopy(GPUVAddr src_address, GPUVAddr dest_address, u64 amount) {
    std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
    if (!buffer_cache.AcceptsDMACopy(src_address, dest_address, amount)) {
        // MaxwellDMA copies it through tracked writes, which notify the texture cache
        return false;
    }
    // Before the copy writes guest memory: images it covers in part publish their other bytes
    texture_cache.NotifyUnsafeWrite(dest_address, amount, VideoCommon::NULL_IMAGE_ID, true);
    return buffer_cache.DMACopy(src_address, dest_address, amount);
}

template <bool IS_IMAGE_UPLOAD>
bool AccelerateDMA::DmaBufferImageCopy(const Tegra::DMA::ImageCopy& copy_info,
                                       const Tegra::DMA::BufferOperand& buffer_operand,
                                       const Tegra::DMA::ImageOperand& image_operand) {
    std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
    const VideoCommon::ImageId image_id = texture_cache.DmaImageId(image_operand, IS_IMAGE_UPLOAD);
    if (image_id == VideoCommon::NULL_IMAGE_ID) {
        return false;
    }
    const u64 full_buffer_size = static_cast<u64>(buffer_operand.pitch) * buffer_operand.height;
    if (full_buffer_size == 0 || full_buffer_size > (std::numeric_limits<u32>::max)()) {
        return false;
    }
    const u32 buffer_size = static_cast<u32>(full_buffer_size);
    const u32 required_alignment =
        IS_IMAGE_UPLOAD ? 1U : BytesPerBlock(texture_cache.ImageFormat(image_id));
    if (!buffer_cache.CanObtainContinuousBuffer(buffer_operand.address, buffer_size,
                                                required_alignment)) {
        return false;
    }
    if constexpr (!IS_IMAGE_UPLOAD) {
        // A packed depth-stencil download copies whole 32-bit texels row by row: the rows must
        // be texel-aligned, else the copy is left to the CPU path.
        if (texture_cache.GetImage(image_id).CanPackDepthStencil()) {
            const u64 bpp = image_operand.bytes_per_pixel;
            if (!IsD24S8DmaLayout(bpp * copy_info.length_x, bpp * buffer_operand.pitch,
                                  bpp * image_operand.params.origin.x.Value()) ||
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
            const u32 level = static_cast<u32>(copy.image_subresource.base_level);
            if (copy.image_extent.height > copy.buffer_image_height ||
                u64{copy.buffer_row_length} * copy.image_extent.height * 4 > full_buffer_size ||
                u64{static_cast<u32>(copy.image_offset.x)} + copy.image_extent.width >
                    std::max(image->info.size.width >> level, 1U) ||
                u64{static_cast<u32>(copy.image_offset.y)} + copy.image_extent.height >
                    std::max(image->info.size.height >> level, 1U)) {
                return false;
            }
        }
        texture_cache.DownloadImageIntoBuffer(image, buffer->Handle(), offset, copy_span);
    }
    return true;
}

bool AccelerateDMA::ImageToBuffer(const Tegra::DMA::ImageCopy& copy_info,
                                  const Tegra::DMA::ImageOperand& image_operand,
                                  const Tegra::DMA::BufferOperand& buffer_operand) {
    return DmaBufferImageCopy<false>(copy_info, buffer_operand, image_operand);
}

bool AccelerateDMA::BufferToImage(const Tegra::DMA::ImageCopy& copy_info,
                                  const Tegra::DMA::BufferOperand& buffer_operand,
                                  const Tegra::DMA::ImageOperand& image_operand) {
    return DmaBufferImageCopy<true>(copy_info, buffer_operand, image_operand);
}

bool AccelerateDMA::ImageToImage(Tegra::MemoryManager& gpu_memory,
                                 const Tegra::DMA::ImageCopy& copy_info,
                                 const Tegra::DMA::ImageOperand& src,
                                 const Tegra::DMA::ImageOperand& dst) {
    const size_t size = Tegra::Engines::DmaImageCopySize(copy_info, src, dst);
    if (size == 0) {
        return false;
    }
    std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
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

void RasterizerVulkan::UpdateDynamicStates() {
    Tegra::Engines::Maxwell3D::Regs& regs = maxwell3d->regs;
    UpdateViewportsState(regs);
    UpdateScissorsState(regs);
    UpdateDepthBias(regs);
    UpdateBlendConstants(regs);
    UpdateDepthBounds(regs);
    UpdateStencilFaces(regs);
    UpdateLineWidth(regs);
    if (device.IsExtExtendedDynamicStateSupported()) {
        UpdateCullMode(regs);
        UpdateDepthCompareOp(regs);
        UpdateFrontFace(regs);
        UpdateStencilOp(regs);

        if (state_tracker.TouchStateEnable()) {
            UpdateDepthBoundsTestEnable(regs);
            UpdateDepthTestEnable(regs);
            UpdateDepthWriteEnable(regs);
            UpdateStencilTestEnable(regs);
            if (device.IsExtExtendedDynamicState2Supported()) {
                UpdatePrimitiveRestartEnable(regs);
                UpdateRasterizerDiscardEnable(regs);
            }
            if (device.IsExtExtendedDynamicState3EnablesSupported()) {
                UpdateLogicOpEnable(regs);
                UpdateDepthClampEnable(regs);
            }
        }
        // Topology can select a different polygon-offset enable without writing any
        // of the StateEnable registers. Check it even when that group is clean.
        if (device.IsExtExtendedDynamicState2Supported()) {
            UpdateDepthBiasEnable(regs);
        }
        if (device.IsExtExtendedDynamicState2ExtrasSupported()) {
            UpdateLogicOp(regs);
        }
        if (device.IsExtExtendedDynamicState3Supported()) {
            UpdateBlending(regs);
        }
    }
    if (has_dynamic_vertex_input) {
        UpdateVertexInput(regs);
    }
}

void RasterizerVulkan::HandleTransformFeedback() {
    const Tegra::Engines::Maxwell3D::Regs& regs = maxwell3d->regs;
    if (!device.IsExtTransformFeedbackSupported()) {
        // The pipelines write what transform feedback captures themselves
        buffer_cache.runtime.SetEmulatedTransformFeedbackEnabled(
            regs.transform_feedback_enabled != 0);
        return;
    }
    query_cache.CounterEnable(VideoCommon::QueryType::StreamingByteCount,
                              regs.transform_feedback_enabled);
    if (regs.transform_feedback_enabled != 0) {
        UNIMPLEMENTED_IF(regs.IsShaderConfigEnabled(Maxwell::ShaderType::TessellationInit) ||
                         regs.IsShaderConfigEnabled(Maxwell::ShaderType::Tessellation));
    }
}

void RasterizerVulkan::SetDepthCompareOffset(float offset) {
    if (depth_compare_offset != offset) {
        depth_compare_offset = offset;
        state_tracker.InvalidateViewports();
    }
}

void RasterizerVulkan::UpdateViewportsState(const VideoCommon::IR::DrawBlocks& blocks) {
    const float depth_offset = EmulatedDepthCompareOffset(device, blocks);
    SetDepthCompareOffset(depth_offset);
    if (!state_tracker.TouchViewports()) {
        return;
    }
    maxwell3d->dirty.flags[Dirty::Scissors] = true;
    const float scale = texture_cache.IsRescaling() ? videoSettings.resolution_info.up_factor : 1.0f;
    const ViewportList list = BlockViewports(device, *blocks.viewports, scale, depth_offset);
    if (VideoCommon::IR::GetMode() == VideoCommon::IR::Mode::Verify &&
        !SameViewports(list, RegisterViewports(device, maxwell3d->regs, scale, depth_offset),
                       scale)) {
        VideoCommon::IR::ReportBackendMismatch(VideoCommon::IR::BlockKind::Viewports);
    }
    scheduler.Record([this, list](vk::CommandBuffer cmdbuf) {
        const u32 num_viewports = std::min<u32>(device.GetMaxViewports(), Maxwell::NumViewports);
        cmdbuf.SetViewport(0, vk::Span<VkViewport>(list.data(), num_viewports));
    });
}

void RasterizerVulkan::UpdateScissorsState(const VideoCommon::IR::ViewportsBlock& block) {
    if (!state_tracker.TouchScissors()) {
        return;
    }
    const bool scaled = texture_cache.IsRescaling();
    const u32 up_scale = scaled ? videoSettings.resolution_info.up_scale : 1U;
    const u32 down_shift = scaled ? videoSettings.resolution_info.down_shift : 0U;
    const ScissorList list = BlockScissors(block, up_scale, down_shift);
    if (VideoCommon::IR::GetMode() == VideoCommon::IR::Mode::Verify) {
        const ScissorList from_registers = RegisterScissors(maxwell3d->regs, up_scale, down_shift);
        if (std::memcmp(&list, &from_registers, sizeof(list)) != 0) {
            VideoCommon::IR::ReportBackendMismatch(VideoCommon::IR::BlockKind::Viewports);
        }
    }
    scheduler.Record([this, list](vk::CommandBuffer cmdbuf) {
        const u32 num_scissors = std::min<u32>(device.GetMaxViewports(), Maxwell::NumViewports);
        cmdbuf.SetScissor(0, vk::Span<VkRect2D>(list.data(), num_scissors));
    });
}

void RasterizerVulkan::UpdateViewportsState(Tegra::Engines::Maxwell3D::Regs& regs) {
    const float depth_offset = EmulatedDepthCompareOffset(device, regs);
    SetDepthCompareOffset(depth_offset);
    if (!state_tracker.TouchViewports()) {
        return;
    }
    maxwell3d->dirty.flags[Dirty::Scissors] = true;
    const float scale = texture_cache.IsRescaling() ? videoSettings.resolution_info.up_factor : 1.0f;
    if (!regs.viewport_scale_offset_enabled) {
        const VkViewport viewport = SurfaceClipViewport(
            regs.surface_clip.x, regs.surface_clip.y, regs.surface_clip.width,
            regs.surface_clip.height,
            regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft, scale);
        scheduler.Record([this, viewport](vk::CommandBuffer cmdbuf) {
            const u32 num_viewports = std::min<u32>(device.GetMaxViewports(), Maxwell::NumViewports);
            std::array<VkViewport, Maxwell::NumViewports> viewport_list;
            viewport_list.fill(viewport);
            const vk::Span<VkViewport> viewports(viewport_list.data(), num_viewports);
            cmdbuf.SetViewport(0, viewports);
        });
        return;
    }
    std::array<VkViewport, Maxwell::NumViewports> viewport_list;
    for (size_t index = 0; index < viewport_list.size(); ++index) {
        viewport_list[index] = GetViewportState(device, regs, index, scale, depth_offset);
    }
    scheduler.Record([this, viewport_list](vk::CommandBuffer cmdbuf) {
        const u32 num_viewports = std::min<u32>(device.GetMaxViewports(), Maxwell::NumViewports);
        const vk::Span<VkViewport> viewports(viewport_list.data(), num_viewports);
        cmdbuf.SetViewport(0, viewports);
    });
}

void RasterizerVulkan::UpdateScissorsState(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchScissors()) {
        return;
    }
    const bool scaled = texture_cache.IsRescaling();
    const u32 up_scale = scaled ? videoSettings.resolution_info.up_scale : 1U;
    const u32 down_shift = scaled ? videoSettings.resolution_info.down_shift : 0U;
    if (!regs.viewport_scale_offset_enabled) {
        const VkRect2D scissor = SurfaceClipScissor(
            regs.surface_clip.x, regs.surface_clip.y, regs.surface_clip.width,
            regs.surface_clip.height, up_scale, down_shift);
        scheduler.Record([this, scissor](vk::CommandBuffer cmdbuf) {
            const u32 num_scissors = std::min<u32>(device.GetMaxViewports(), Maxwell::NumViewports);
            std::array<VkRect2D, Maxwell::NumViewports> scissor_list;
            scissor_list.fill(scissor);
            const vk::Span<VkRect2D> scissors(scissor_list.data(), num_scissors);
            cmdbuf.SetScissor(0, scissors);
        });
        return;
    }
    std::array<VkRect2D, Maxwell::NumViewports> scissor_list;
    for (size_t index = 0; index < scissor_list.size(); ++index) {
        scissor_list[index] = GetScissorState(regs, index, up_scale, down_shift);
    }
    scheduler.Record([this, scissor_list](vk::CommandBuffer cmdbuf) {
        const u32 num_scissors = std::min<u32>(device.GetMaxViewports(), Maxwell::NumViewports);
        const vk::Span<VkRect2D> scissors(scissor_list.data(), num_scissors);
        cmdbuf.SetScissor(0, scissors);
    });
}

float RasterizerVulkan::ScaleD24DepthBias(float units) const {
    if (device.SupportsD24DepthBuffer() || program_id != 0x1006A800016E000ULL) {
        return units;
    }
    // Only activate this in Super Smash Brothers Ultimate
    // the base formulas can be obtained from here:
    //   https://docs.microsoft.com/en-us/windows/win32/direct3d11/d3d10-graphics-programming-guide-output-merger-stage-depth-bias
    const double rescale_factor =
        static_cast<double>(1ULL << (32 - 24)) / (static_cast<double>(0x1.ep+127));
    return static_cast<float>(static_cast<double>(units) * rescale_factor);
}

void RasterizerVulkan::UpdateDepthBias(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchDepthBias()) {
        return;
    }
    float units = regs.depth_bias / 2.0f;
    const bool is_d24 = regs.zeta.format == Tegra::DepthFormat::Z24_UNORM_S8_UINT ||
                        regs.zeta.format == Tegra::DepthFormat::X8Z24_UNORM ||
                        regs.zeta.format == Tegra::DepthFormat::S8Z24_UNORM ||
                        regs.zeta.format == Tegra::DepthFormat::V8Z24_UNORM;
    if (is_d24) {
        units = ScaleD24DepthBias(units);
    }
    scheduler.Record([constant = units, clamp = regs.depth_bias_clamp,
                      factor = regs.slope_scale_depth_bias](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetDepthBias(constant, clamp, factor);
    });
}

void RasterizerVulkan::UpdateBlendConstants(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchBlendConstants()) {
        return;
    }
    const std::array blend_color = {regs.blend_color.r, regs.blend_color.g, regs.blend_color.b,
                                    regs.blend_color.a};
    scheduler.Record(
        [blend_color](vk::CommandBuffer cmdbuf) { cmdbuf.SetBlendConstants(blend_color.data()); });
}

void RasterizerVulkan::UpdateDepthBounds(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchDepthBounds() || !device.CanUseDepthBoundsDynamicState()) {
        return;
    }
    scheduler.Record([min = regs.depth_bounds[0], max = regs.depth_bounds[1]](
                         vk::CommandBuffer cmdbuf) { cmdbuf.SetDepthBounds(min, max); });
}

void RasterizerVulkan::UpdateStencilFaces(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchStencilProperties()) {
        return;
    }
    bool update_references = state_tracker.TouchStencilReference();
    bool update_write_mask = state_tracker.TouchStencilWriteMask();
    bool update_compare_masks = state_tracker.TouchStencilCompare();
    if (state_tracker.TouchStencilSide(regs.stencil_two_side_enable != 0)) {
        update_references = true;
        update_write_mask = true;
        update_compare_masks = true;
    }
    if (update_references) {
        [&]() {
            bool changed;
            if (regs.stencil_two_side_enable) {
                const bool front_changed =
                    state_tracker.CheckStencilReferenceFront(regs.stencil_front_ref);
                const bool back_changed =
                    state_tracker.CheckStencilReferenceBack(regs.stencil_back_ref);
                changed = front_changed || back_changed;
            } else {
                const bool front_changed =
                    state_tracker.CheckStencilReferenceFront(regs.stencil_front_ref);
                const bool back_changed =
                    state_tracker.CheckStencilReferenceBack(regs.stencil_front_ref);
                changed = front_changed || back_changed;
            }
            if (!changed) {
                return;
            }
            scheduler.Record([front_ref = regs.stencil_front_ref, back_ref = regs.stencil_back_ref,
                              two_sided = regs.stencil_two_side_enable](vk::CommandBuffer cmdbuf) {
                const bool set_back = two_sided && front_ref != back_ref;
                // Front face
                cmdbuf.SetStencilReference(set_back ? VK_STENCIL_FACE_FRONT_BIT
                                                    : VK_STENCIL_FACE_FRONT_AND_BACK,
                                           front_ref);
                if (set_back) {
                    cmdbuf.SetStencilReference(VK_STENCIL_FACE_BACK_BIT, back_ref);
                }
            });
        }();
    }
    if (update_write_mask) {
        [&]() {
            bool changed;
            if (regs.stencil_two_side_enable) {
                const bool front_changed =
                    state_tracker.CheckStencilWriteMaskFront(regs.stencil_front_mask);
                const bool back_changed =
                    state_tracker.CheckStencilWriteMaskBack(regs.stencil_back_mask);
                changed = front_changed || back_changed;
            } else {
                const bool front_changed =
                    state_tracker.CheckStencilWriteMaskFront(regs.stencil_front_mask);
                const bool back_changed =
                    state_tracker.CheckStencilWriteMaskBack(regs.stencil_front_mask);
                changed = front_changed || back_changed;
            }
            if (!changed) {
                return;
            }
            scheduler.Record([front_write_mask = regs.stencil_front_mask,
                              back_write_mask = regs.stencil_back_mask,
                              two_sided = regs.stencil_two_side_enable](vk::CommandBuffer cmdbuf) {
                const bool set_back = two_sided && front_write_mask != back_write_mask;
                // Front face
                cmdbuf.SetStencilWriteMask(set_back ? VK_STENCIL_FACE_FRONT_BIT
                                                    : VK_STENCIL_FACE_FRONT_AND_BACK,
                                           front_write_mask);
                if (set_back) {
                    cmdbuf.SetStencilWriteMask(VK_STENCIL_FACE_BACK_BIT, back_write_mask);
                }
            });
        }();
    }
    if (update_compare_masks) {
        [&]() {
            bool changed;
            if (regs.stencil_two_side_enable) {
                const bool front_changed =
                    state_tracker.CheckStencilCompareMaskFront(regs.stencil_front_func_mask);
                const bool back_changed =
                    state_tracker.CheckStencilCompareMaskBack(regs.stencil_back_func_mask);
                changed = front_changed || back_changed;
            } else {
                const bool front_changed =
                    state_tracker.CheckStencilCompareMaskFront(regs.stencil_front_func_mask);
                const bool back_changed =
                    state_tracker.CheckStencilCompareMaskBack(regs.stencil_front_func_mask);
                changed = front_changed || back_changed;
            }
            if (!changed) {
                return;
            }
            scheduler.Record([front_test_mask = regs.stencil_front_func_mask,
                              back_test_mask = regs.stencil_back_func_mask,
                              two_sided = regs.stencil_two_side_enable](vk::CommandBuffer cmdbuf) {
                const bool set_back = two_sided && front_test_mask != back_test_mask;
                // Front face
                cmdbuf.SetStencilCompareMask(set_back ? VK_STENCIL_FACE_FRONT_BIT
                                                      : VK_STENCIL_FACE_FRONT_AND_BACK,
                                             front_test_mask);
                if (set_back) {
                    cmdbuf.SetStencilCompareMask(VK_STENCIL_FACE_BACK_BIT, back_test_mask);
                }
            });
        }();
    }
    state_tracker.ClearStencilReset();
}

void RasterizerVulkan::UpdateLineWidth(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchLineWidth()) {
        return;
    }
    const float width =
        regs.line_anti_alias_enable ? regs.line_width_smooth : regs.line_width_aliased;
    scheduler.Record([width](vk::CommandBuffer cmdbuf) { cmdbuf.SetLineWidth(width); });
}

void RasterizerVulkan::UpdateCullMode(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchCullMode()) {
        return;
    }
    scheduler.Record([enabled = regs.gl_cull_test_enabled,
                      cull_face = regs.gl_cull_face](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetCullModeEXT(enabled ? MaxwellToVK::CullFace(cull_face) : VK_CULL_MODE_NONE);
    });
}

void RasterizerVulkan::UpdateDepthBoundsTestEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchDepthBoundsTestEnable() || !device.CanUseDepthBoundsDynamicState()) {
        return;
    }
    bool enabled = regs.depth_bounds_enable;
    if (enabled && !device.IsDepthBoundsSupported()) {
        LOG_WARNING(Render_Vulkan, "Depth bounds is enabled but not supported");
        enabled = false;
    }
    scheduler.Record([enable = enabled](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetDepthBoundsTestEnableEXT(enable);
    });
}

void RasterizerVulkan::UpdateDepthTestEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchDepthTestEnable()) {
        return;
    }
    scheduler.Record([enable = regs.depth_test_enable](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetDepthTestEnableEXT(enable);
    });
}

void RasterizerVulkan::UpdateDepthWriteEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchDepthWriteEnable()) {
        return;
    }
    scheduler.Record([enable = regs.depth_write_enabled](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetDepthWriteEnableEXT(enable);
    });
}

void RasterizerVulkan::UpdatePrimitiveRestartEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchPrimitiveRestartEnable()) {
        return;
    }
    scheduler.Record([enable = regs.primitive_restart.enabled](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetPrimitiveRestartEnableEXT(enable);
    });
}

void RasterizerVulkan::UpdateRasterizerDiscardEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchRasterizerDiscardEnable()) {
        return;
    }
    scheduler.Record([disable = regs.rasterize_enable](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetRasterizerDiscardEnableEXT(disable == 0);
    });
}

void RasterizerVulkan::UpdateDepthBiasEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    // The guest has separate point, line and polygon enables. Changing topology
    // selects a different enable even when none of those registers were written.
    const Tegra::Engines::PrimitiveTopology topology = maxwell3d->draw_manager->GetDrawState().topology;
    const bool topology_changed = state_tracker.ChangePrimitiveTopology(topology);
    if (!state_tracker.TouchDepthBiasEnable() && !topology_changed) {
        return;
    }
    constexpr size_t POINT = 0;
    constexpr size_t LINE = 1;
    constexpr size_t POLYGON = 2;
    static constexpr std::array POLYGON_OFFSET_ENABLE_LUT = {
        POINT,   // Points
        LINE,    // Lines
        LINE,    // LineLoop
        LINE,    // LineStrip
        POLYGON, // Triangles
        POLYGON, // TriangleStrip
        POLYGON, // TriangleFan
        POLYGON, // Quads
        POLYGON, // QuadStrip
        POLYGON, // Polygon
        LINE,    // LinesAdjacency
        LINE,    // LineStripAdjacency
        POLYGON, // TrianglesAdjacency
        POLYGON, // TriangleStripAdjacency
        POLYGON, // Patches
    };
    const std::array enabled_lut{
        regs.polygon_offset_point_enable,
        regs.polygon_offset_line_enable,
        regs.polygon_offset_fill_enable,
    };
    const u32 topology_index = static_cast<u32>(topology);
    const u32 enable = enabled_lut[POLYGON_OFFSET_ENABLE_LUT[topology_index]];
    scheduler.Record(
        [enable](vk::CommandBuffer cmdbuf) { cmdbuf.SetDepthBiasEnableEXT(enable != 0); });
}

void RasterizerVulkan::UpdateLogicOpEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchLogicOpEnable()) {
        return;
    }
    scheduler.Record([enable = regs.logic_op.enable](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetLogicOpEnableEXT(enable != 0);
    });
}

void RasterizerVulkan::UpdateDepthClampEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchDepthClampEnable()) {
        return;
    }
    bool is_enabled = !(regs.viewport_clip_control.geometry_clip ==
                            Maxwell::ViewportClipControl::GeometryClip::Passthrough ||
                        regs.viewport_clip_control.geometry_clip ==
                            Maxwell::ViewportClipControl::GeometryClip::FrustumXYZ ||
                        regs.viewport_clip_control.geometry_clip ==
                            Maxwell::ViewportClipControl::GeometryClip::FrustumZ);
    scheduler.Record(
        [is_enabled](vk::CommandBuffer cmdbuf) { cmdbuf.SetDepthClampEnableEXT(is_enabled); });
}

void RasterizerVulkan::UpdateDepthCompareOp(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchDepthCompareOp()) {
        return;
    }
    scheduler.Record([func = regs.depth_test_func](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetDepthCompareOpEXT(MaxwellToVK::ComparisonOp(func));
    });
}

void RasterizerVulkan::UpdateFrontFace(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchFrontFace()) {
        return;
    }

    VkFrontFace front_face = MaxwellToVK::FrontFace(regs.gl_front_face);
    if (regs.window_origin.flip_y != 0) {
        front_face = front_face == VK_FRONT_FACE_CLOCKWISE ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                           : VK_FRONT_FACE_CLOCKWISE;
    }
    scheduler.Record(
        [front_face](vk::CommandBuffer cmdbuf) { cmdbuf.SetFrontFaceEXT(front_face); });
}

void RasterizerVulkan::UpdateStencilOp(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchStencilOp()) {
        return;
    }
    const Maxwell::StencilOp::Op fail = regs.stencil_front_op.fail;
    const Maxwell::StencilOp::Op zfail = regs.stencil_front_op.zfail;
    const Maxwell::StencilOp::Op zpass = regs.stencil_front_op.zpass;
    const Maxwell::ComparisonOp compare = regs.stencil_front_op.func;
    if (regs.stencil_two_side_enable) {
        // Separate stencil op per face
        const Maxwell::StencilOp::Op back_fail = regs.stencil_back_op.fail;
        const Maxwell::StencilOp::Op back_zfail = regs.stencil_back_op.zfail;
        const Maxwell::StencilOp::Op back_zpass = regs.stencil_back_op.zpass;
        const Maxwell::ComparisonOp back_compare = regs.stencil_back_op.func;
        scheduler.Record([fail, zfail, zpass, compare, back_fail, back_zfail, back_zpass,
                          back_compare](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetStencilOpEXT(VK_STENCIL_FACE_FRONT_BIT, MaxwellToVK::StencilOp(fail),
                                   MaxwellToVK::StencilOp(zpass), MaxwellToVK::StencilOp(zfail),
                                   MaxwellToVK::ComparisonOp(compare));
            cmdbuf.SetStencilOpEXT(VK_STENCIL_FACE_BACK_BIT, MaxwellToVK::StencilOp(back_fail),
                                   MaxwellToVK::StencilOp(back_zpass),
                                   MaxwellToVK::StencilOp(back_zfail),
                                   MaxwellToVK::ComparisonOp(back_compare));
        });
    } else {
        // Front face defines the stencil op of both faces
        scheduler.Record([fail, zfail, zpass, compare](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetStencilOpEXT(VK_STENCIL_FACE_FRONT_AND_BACK, MaxwellToVK::StencilOp(fail),
                                   MaxwellToVK::StencilOp(zpass), MaxwellToVK::StencilOp(zfail),
                                   MaxwellToVK::ComparisonOp(compare));
        });
    }
}

void RasterizerVulkan::UpdateLogicOp(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchLogicOp()) {
        return;
    }
    const u32 op_value = static_cast<u32>(regs.logic_op.op);
    VkLogicOp op = op_value >= 0x1500 && op_value < 0x1510 ? static_cast<VkLogicOp>(op_value - 0x1500)
                                                      : VK_LOGIC_OP_NO_OP;
    scheduler.Record([op](vk::CommandBuffer cmdbuf) { cmdbuf.SetLogicOpEXT(op); });
}

void RasterizerVulkan::UpdateBlending(Tegra::Engines::Maxwell3D::Regs& regs) {
    // Blending is off for an integer target, and that is read from the targets' formats, which
    // do not dirty the blend state: a draw that only switches a target between a float and an
    // integer format has to record the enables again. The raw formats are compared first, so a
    // draw whose targets did not change converts nothing.
    u64 target_formats = 0;
    for (size_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
        target_formats |= u64{static_cast<u8>(regs.rt[index].format)} << (index * 8);
    }
    bool targets_changed = false;
    if (target_formats != last_target_formats) {
        last_target_formats = target_formats;
        u32 integer_targets = 0;
        for (size_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
            const Tegra::RenderTargetFormat rt_format = regs.rt[index].format;
            if (rt_format != Tegra::RenderTargetFormat::NONE &&
                IsPixelFormatInteger(
                    VideoCore::Surface::PixelFormatFromRenderTargetFormat(rt_format))) {
                integer_targets |= 1U << index;
            }
        }
        targets_changed = integer_targets != last_integer_targets;
        last_integer_targets = integer_targets;
    }
    if (!state_tracker.TouchBlending() && !targets_changed) {
        return;
    }

    if (state_tracker.TouchColorMask()) {
        std::array<VkColorComponentFlags, Maxwell::NumRenderTargets> setup_masks{};
        for (size_t index = 0; index < Maxwell::NumRenderTargets; index++) {
            const Maxwell::ColorMask& mask = regs.color_mask[regs.color_mask_common ? 0 : index];
            VkColorComponentFlags& current = setup_masks[index];
            if (mask.R) {
                current |= VK_COLOR_COMPONENT_R_BIT;
            }
            if (mask.G) {
                current |= VK_COLOR_COMPONENT_G_BIT;
            }
            if (mask.B) {
                current |= VK_COLOR_COMPONENT_B_BIT;
            }
            if (mask.A) {
                current |= VK_COLOR_COMPONENT_A_BIT;
            }
        }
        scheduler.Record([setup_masks](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetColorWriteMaskEXT(0, setup_masks);
        });
    }

    if (state_tracker.TouchBlendEnable() || targets_changed) {
        std::array<VkBool32, Maxwell::NumRenderTargets> setup_enables{};
        for (size_t index = 0; index < Maxwell::NumRenderTargets; ++index) {
            // Blending is not defined for integer formats.
            const bool is_integer = ((last_integer_targets >> index) & 1) != 0;
            setup_enables[index] =
                regs.blend.enable[index] != 0 && !is_integer ? VK_TRUE : VK_FALSE;
        }
        scheduler.Record([setup_enables](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetColorBlendEnableEXT(0, setup_enables);
        });
    }

    if (state_tracker.TouchBlendEquations()) {
        std::array<VkColorBlendEquationEXT, Maxwell::NumRenderTargets> setup_blends{};
        for (size_t index = 0; index < Maxwell::NumRenderTargets; index++) {
            const auto blend_setup = [&]<typename T>(const T& guest_blend) {
                VkColorBlendEquationEXT& host_blend = setup_blends[index];
                host_blend.srcColorBlendFactor = MaxwellToVK::BlendFactor(guest_blend.color_source);
                host_blend.dstColorBlendFactor = MaxwellToVK::BlendFactor(guest_blend.color_dest);
                host_blend.colorBlendOp = MaxwellToVK::BlendEquation(guest_blend.color_op);
                host_blend.srcAlphaBlendFactor = MaxwellToVK::BlendFactor(guest_blend.alpha_source);
                host_blend.dstAlphaBlendFactor = MaxwellToVK::BlendFactor(guest_blend.alpha_dest);
                host_blend.alphaBlendOp = MaxwellToVK::BlendEquation(guest_blend.alpha_op);
            };
            if (!regs.blend_per_target_enabled) {
                blend_setup(regs.blend);
                continue;
            }
            blend_setup(regs.blend_per_target[index]);
        }
        scheduler.Record([setup_blends](vk::CommandBuffer cmdbuf) {
            cmdbuf.SetColorBlendEquationEXT(0, setup_blends);
        });
    }
}

void RasterizerVulkan::UpdateStencilTestEnable(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!state_tracker.TouchStencilTestEnable()) {
        return;
    }
    scheduler.Record([enable = regs.stencil_enable](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetStencilTestEnableEXT(enable);
    });
}

void RasterizerVulkan::UpdateVertexInput(Tegra::Engines::Maxwell3D::Regs& regs) {
    if (!maxwell3d->dirty.flags[Dirty::VertexInput]) {
        return;
    }
    RefreshVertexInput(regs);
}

void RasterizerVulkan::RefreshVertexInput(Tegra::Engines::Maxwell3D::Regs& regs) {
    boost::container::static_vector<VkVertexInputBindingDescription2EXT, 32> bindings;
    boost::container::static_vector<VkVertexInputAttributeDescription2EXT, 32> attributes;

    // vkCmdSetVertexInputEXT replaces the complete vertex input state. In particular, attributes
    // absent from the command become undefined, even when only one guest attribute was dirty.
    const u32 max_attributes = Maxwell::NumVertexAttributes;
    const u32 max_bindings = Maxwell::NumVertexArrays;
    static_assert(max_attributes == VertexInputMapping::NUM_SLOTS &&
                  max_bindings == VertexInputMapping::NUM_SLOTS);
    u32 used_bindings{};
    for (u32 index = 0; index < max_attributes; ++index) {
        const Maxwell::VertexAttribute attribute{regs.vertex_attrib_format[index]};
        const u32 binding{attribute.buffer};
        if (attribute.constant || binding >= max_bindings) {
            continue;
        }
        VkFormat& format = vertex_format_cache[(static_cast<u32>(attribute.type.Value()) << 6) |
                                               static_cast<u32>(attribute.size.Value())];
        if (format == VK_FORMAT_UNDEFINED) [[unlikely]] {
            format = MaxwellToVK::VertexFormat(device, attribute.type, attribute.size);
        }
        attributes.push_back({
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
            .pNext = nullptr,
            .location = index,
            .binding = binding,
            .format = format,
            .offset = attribute.offset,
        });
        used_bindings |= u32{1} << binding;
    }
    while (used_bindings != 0) {
        const u32 binding = static_cast<u32>(std::countr_zero(used_bindings));
        used_bindings &= used_bindings - 1;
        const Maxwell::VertexStream& input_binding{regs.vertex_streams[binding]};
        const bool is_instanced{regs.vertex_stream_instances.IsInstancingEnabled(binding)};
        bindings.push_back({
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .pNext = nullptr,
            .binding = binding,
            .stride = input_binding.stride,
            .inputRate = is_instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
            .divisor = is_instanced ? input_binding.frequency : 1,
        });
    }
    ClearVertexInputFlags();
    scheduler.Record([bindings, attributes](vk::CommandBuffer cmdbuf) {
        cmdbuf.SetVertexInputEXT(bindings, attributes);
    });
}

void RasterizerVulkan::ClearVertexInputFlags() {
    // Clear the per-slot flags together instead of 64 read/modify/write operations.
    static const Tegra::Engines::Maxwell3D::DirtyState::Flags clean_mask = [] {
        Tegra::Engines::Maxwell3D::DirtyState::Flags mask;
        mask.set();
        mask.reset(Dirty::VertexInput);
        for (size_t index = 0; index < Maxwell::NumVertexAttributes; ++index) {
            mask.reset(Dirty::VertexAttribute0 + index);
        }
        for (size_t index = 0; index < Maxwell::NumVertexArrays; ++index) {
            mask.reset(Dirty::VertexBinding0 + index);
        }
        return mask;
    }();
    maxwell3d->dirty.flags &= clean_mask;
}

void RasterizerVulkan::InitializeChannel(Tegra::Control::ChannelState& channel) {
    CreateChannel(channel);
    {
        std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
        texture_cache.CreateChannel(channel);
        buffer_cache.CreateChannel(channel);
    }
    pipeline_cache.CreateChannel(channel);
    query_cache.CreateChannel(channel);
    state_tracker.SetupTables(channel);
}

void RasterizerVulkan::BindChannel(Tegra::Control::ChannelState& channel) {
    // They belong to the channel
    SetDrawBlocks(nullptr);
    const s32 channel_id = channel.bind_id;
    BindToChannel(channel_id);
    {
        std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
        texture_cache.BindToChannel(channel_id);
        buffer_cache.BindToChannel(channel_id);
    }
    pipeline_cache.BindToChannel(channel_id);
    query_cache.BindToChannel(channel_id);
    state_tracker.ChangeChannel(channel);
    state_tracker.InvalidateState();
    // The buffer changes of another channel are not recorded in this one
    ChangeMemoryEpoch();
}

void RasterizerVulkan::ReleaseChannel(s32 channel_id) {
    // They belong to the channel
    SetDrawBlocks(nullptr);
    EraseChannel(channel_id);
    {
        std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
        texture_cache.EraseChannel(channel_id);
        buffer_cache.EraseChannel(channel_id);
    }
    pipeline_cache.EraseChannel(channel_id);
    query_cache.EraseChannel(channel_id);
}
} // namespace Vulkan
