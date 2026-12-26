// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Draws of RasterizerMetal: each stage of DrawImpl fills a part of a DrawContext, and the last
// one hands it to the worker

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <mutex>
#include <span>

#include <boost/container/small_vector.hpp>

#include "video_settings.h"
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "common/scope_exit.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/ir/depth_compare.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/metal_common/metal_device.h"
#include "yuzu_video_core/renderer_metal/ir_to_mtl.h"
#include "yuzu_video_core/renderer_metal/metal_options.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_verify.h"
#include "yuzu_video_core/renderer_metal/mtl_rasterizer.h"
#include "yuzu_video_core/renderer_metal/mtl_scheduler.h"
#include "yuzu_video_core/surface.h"

namespace Metal {

using Tegra::Engines::Maxwell3D;

namespace {

VideoCommon::Dirty::GroupFlags MakeGroupFlags() {
    using Group = IR::StateGroup;
    VideoCommon::Dirty::GroupFlags table = VideoCommon::Dirty::CommonGroupFlags();
    // What BuildFixedPipelineState reads
    for (const Group group :
         {Group::OutputFormats, Group::VertexStrides, Group::LineWidth, Group::CullMode,
          Group::Discard, Group::RasterPipeline, Group::DepthBoundsTest, Group::DepthCompare,
          Group::DepthTest, Group::DepthWrite, Group::ColorMasks, Group::BlendEnables,
          Group::BlendEquations, Group::AlphaTest, Group::LogicOp, Group::LogicOpEnable,
          Group::VertexInput, Group::CaptureLayout}) {
        VideoCommon::Dirty::SetGroupFlags(table, group, {Dirty::PipelineState});
    }
    for (const Group group : {Group::ViewportRects, Group::Scissors, Group::ViewportSwizzles}) {
        VideoCommon::Dirty::SetGroupFlags(table, group, {Dirty::Viewports});
    }
    return table;
}

const VideoCommon::Dirty::GroupFlags GROUP_FLAGS = MakeGroupFlags();

constexpr uint32_t PACK_CULL_SHIFT = 0;       // 2 bits
constexpr uint32_t PACK_WINDING_SHIFT = 2;    // 1 bit
constexpr uint32_t PACK_DEPTH_CLIP_SHIFT = 3; // 1 bit
constexpr uint32_t PACK_FILL_SHIFT = 4;       // 1 bit
constexpr uint32_t PACK_PRIMITIVE_SHIFT = 5;  // 3 bits
constexpr uint32_t PACK_IS_INDEXED_BIT = 1u << 8;
constexpr uint32_t PACK_INDEX_U32_BIT = 1u << 9;
constexpr uint32_t PACK_VERTEX_GPU_TEX_BIT = 1u << 10;
constexpr uint32_t PACK_NEED_FPUSH_BIT = 1u << 11;
constexpr uint32_t PACK_NEED_VPUSH_BIT = 1u << 12;
constexpr uint32_t PACK_VERTEX_STORAGE_FRAME_BIT = 1u << 13;

static_assert(std::is_same_v<decltype(CommandContext::PushConstantState::pointer_windows),
                             Shader::Backend::SPIRV::PointerWindowWords>);

/// Bytes of the graphics push constants a draw sends: the pointer windows only when its shaders
/// search them
uint32_t PushConstantsSize(const CommandContext::PushConstantState& state) {
    return state.has_pointer_windows
               ? static_cast<uint32_t>(sizeof(Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows))
               : static_cast<uint32_t>(sizeof(Shader::Backend::SPIRV::GraphicsPushConstants));
}

[[nodiscard]] RenderEncoder ApplyDrawRenderState(
    CommandContext& context, GraphicsPipeline* pipeline, MTL::DepthStencilState* depth_stencil,
    uint32_t packed_flags, uint32_t visibility_slot, uint64_t vertex_arg_addr, uint64_t fragment_arg_addr,
    uint64_t vertex_table_arg_addr, uint64_t fragment_table_arg_addr, uint32_t stream_mask,
    std::span<const uint64_t> stream_addrs, MTL::Texture* d24_equal_depth_tex = nullptr) {
    constexpr uint32_t NO_VIS_SLOT = ~0u;
    RenderEncoder encoder = context.CurrentRender();
    if (encoder == nullptr) {
        // Anything needing a blit or compute encoder between the pass
        // request and this draw closes it, and the draw vanishes silently.
        static std::atomic<uint32_t> skipped{0};
        const uint32_t count = ++skipped;
        if (std::has_single_bit(count)) {
            LOG_WARNING(Render_Metal, "Skipped {} draw(s): render encoder closed underneath",
                        count);
        }
        return {};
    }

    pipeline->WaitBuilt();
    MTL::RenderPipelineState* const pipeline_state = pipeline->Handle();
    if (pipeline_state == nullptr) {
        static std::atomic<uint32_t> skipped{0};
        const uint32_t count = ++skipped;
        if (std::has_single_bit(count)) {
            LOG_WARNING(Render_Metal, "Skipped {} draw(s): pipeline failed to build", count);
        }
        return {};
    }

    // Only what changed since the last draw on this encoder. Re-setting a
    // pipeline or depth-stencil object is real driver work.
    CommandContext::RenderStateCache& cache = context.RenderCache();
    const bool vertex_reads_gpu_texture = (packed_flags & PACK_VERTEX_GPU_TEX_BIT) != 0;
    const bool needs_queue_barrier = context.NeedsVertexBarrierFor(
        vertex_reads_gpu_texture, pipeline->VertexReadsBuffers() || stream_mask != 0);
    if (needs_queue_barrier) {
        encoder->barrierAfterQueueStages(
            static_cast<MTL::Stages>(MTL::StageVertex | MTL::StageFragment), MTL::StageVertex,
            MTL4::VisibilityOptionDevice);
        encoder->barrierAfterEncoderStages(
            MTL::StageVertex, static_cast<MTL::Stages>(MTL::StageVertex | MTL::StageFragment),
            MTL4::VisibilityOptionDevice);
        context.MarkVertexBarrierDone();
    } else if (cache.has_drawn && (packed_flags & PACK_VERTEX_STORAGE_FRAME_BIT) != 0) {
        // Metal 4 does not implicitly order vertex-stage visibility between consecutive draws
        // in the same render encoder; only pay this barrier on frames that perform vertex-stage
        // storage writes (e.g. XC3 SSBO skinning) so non-skinning titles like TOTK pay zero cost.
        encoder->barrierAfterEncoderStages(MTL::StageVertex, MTL::StageVertex,
                                           MTL4::VisibilityOptionDevice);
    }
    cache.has_drawn = true;
    if (pipeline->HasStorageWrites()) {
        context.NoteRenderStorageWrite();
    }
    if (cache.visibility_slot != visibility_slot) {
        // Counting is only legal when the pass this encoder was opened with
        // named a visibility buffer. Asking anyway does not fail cleanly -
        // the process dies inside setVisibilityResultMode.
        const bool can_count =
            visibility_slot != NO_VIS_SLOT && context.CurrentPassVisibilityBuffer() != nullptr;
        if (visibility_slot != NO_VIS_SLOT && !can_count) {
            static std::atomic<uint32_t> mismatched{0};
            const uint32_t count = mismatched.fetch_add(1, std::memory_order_relaxed) + 1;
            if (std::has_single_bit(count)) {
                LOG_WARNING(Render_Metal,
                            "Dropped {} occlusion quer(y/ies): the open pass has no "
                            "visibility buffer",
                            count);
            }
        }
        cache.visibility_slot = can_count ? visibility_slot : NO_VIS_SLOT;
        if (!can_count) {
            encoder->setVisibilityResultMode(MTL::VisibilityResultModeDisabled, 0);
        } else {
            encoder->setVisibilityResultMode(MTL::VisibilityResultModeCounting,
                                             visibility_slot * sizeof(uint64_t));
        }
    }
    if (cache.pipeline != pipeline_state) {
        cache.pipeline = pipeline_state;
        encoder->setRenderPipelineState(pipeline_state);
    }
    if (depth_stencil != nullptr && cache.depth_stencil != depth_stencil) {
        cache.depth_stencil = depth_stencil;
        encoder->setDepthStencilState(depth_stencil);
    }
    if (const CommandContext::ViewportState& state = context.Viewports();
        cache.viewport_generation != state.generation) {
        cache.viewport_generation = state.generation;
        encoder->setViewports(state.viewports.data(), state.count);
        encoder->setScissorRects(state.scissors.data(), state.count);
    }
    const uint32_t cull_mode = (packed_flags >> PACK_CULL_SHIFT) & 3u;
    if (cache.cull_mode != cull_mode) {
        cache.cull_mode = cull_mode;
        encoder->setCullMode(static_cast<MTL::CullMode>(cull_mode));
    }
    const uint32_t winding = (packed_flags >> PACK_WINDING_SHIFT) & 1u;
    if (cache.winding != winding) {
        cache.winding = winding;
        encoder->setFrontFacingWinding(static_cast<MTL::Winding>(winding));
    }
    const uint32_t depth_clip = (packed_flags >> PACK_DEPTH_CLIP_SHIFT) & 1u;
    if (cache.depth_clip != depth_clip) {
        cache.depth_clip = depth_clip;
        encoder->setDepthClipMode(static_cast<MTL::DepthClipMode>(depth_clip));
    }
    const uint32_t fill_mode = (packed_flags >> PACK_FILL_SHIFT) & 1u;
    if (cache.fill_mode != fill_mode) {
        cache.fill_mode = fill_mode;
        encoder->setTriangleFillMode(static_cast<MTL::TriangleFillMode>(fill_mode));
    }
    if (const CommandContext::DynamicDrawState& dyn = context.DynamicState();
        cache.dynamic_generation != dyn.generation) {
        cache.dynamic_generation = dyn.generation;
        if (cache.stencil_front != dyn.stencil_front || cache.stencil_back != dyn.stencil_back) {
            cache.stencil_front = dyn.stencil_front;
            cache.stencil_back = dyn.stencil_back;
            encoder->setStencilReferenceValues(dyn.stencil_front, dyn.stencil_back);
        }
        if (!cache.depth_bias_valid || cache.depth_bias != dyn.depth_bias) {
            cache.depth_bias_valid = true;
            cache.depth_bias = dyn.depth_bias;
            encoder->setDepthBias(dyn.depth_bias[0], dyn.depth_bias[1], dyn.depth_bias[2]);
        }
        if (!cache.blend_color_valid || cache.blend_color != dyn.blend_color) {
            cache.blend_color_valid = true;
            cache.blend_color = dyn.blend_color;
            encoder->setBlendColor(dyn.blend_color[0], dyn.blend_color[1], dyn.blend_color[2],
                                   dyn.blend_color[3]);
        }
    }

    if (vertex_arg_addr != 0) {
        if (cache.vertex_addr[BindingMap::ARGUMENT_BUFFER_INDEX] != vertex_arg_addr) {
            cache.vertex_addr[BindingMap::ARGUMENT_BUFFER_INDEX] = vertex_arg_addr;
            encoder->setVertexAddress(vertex_arg_addr, BindingMap::ARGUMENT_BUFFER_INDEX);
        }
    }
    if (vertex_table_arg_addr != 0) {
        if (cache.vertex_addr[BindingMap::VERTEX_TABLE_ARGUMENT_BUFFER_INDEX] !=
            vertex_table_arg_addr) {
            cache.vertex_addr[BindingMap::VERTEX_TABLE_ARGUMENT_BUFFER_INDEX] =
                vertex_table_arg_addr;
            encoder->setVertexAddress(vertex_table_arg_addr,
                                      BindingMap::VERTEX_TABLE_ARGUMENT_BUFFER_INDEX);
        }
    }
    if (fragment_arg_addr != 0) {
        if (cache.fragment_addr != fragment_arg_addr) {
            cache.fragment_addr = fragment_arg_addr;
            encoder->setFragmentAddress(fragment_arg_addr, BindingMap::ARGUMENT_BUFFER_INDEX);
        }
    }
    if (fragment_table_arg_addr != 0) {
        if (cache.fragment_table_addr != fragment_table_arg_addr) {
            cache.fragment_table_addr = fragment_table_arg_addr;
            encoder->setFragmentAddress(fragment_table_arg_addr,
                                        BindingMap::FRAGMENT_TABLE_ARGUMENT_BUFFER_INDEX);
        }
    }
    if ((packed_flags & (PACK_NEED_FPUSH_BIT | PACK_NEED_VPUSH_BIT)) != 0) {
        const CommandContext::PushConstantState& push_state = context.PushConstants();
        if ((packed_flags & PACK_NEED_FPUSH_BIT) != 0 &&
            cache.fragment_push_generation != push_state.generation) {
            cache.fragment_push_generation = push_state.generation;
            const Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows push{
                .base = Shader::Backend::SPIRV::MakeGraphicsPushConstants(
                    push_state.rescaling_masks, std::bit_cast<float>(push_state.down_factor_bits),
                    push_state.fragment_attachment_reads, push_state.render_area),
                .pointer_windows = push_state.pointer_windows,
            };
            encoder->setFragmentBytes(&push, PushConstantsSize(push_state),
                                      BindingMap::FRAGMENT_PUSH_CONSTANT_INDEX);
        }
        if ((packed_flags & PACK_NEED_VPUSH_BIT) != 0 &&
            cache.vertex_push_generation != push_state.generation) {
            cache.vertex_push_generation = push_state.generation;
            const Shader::Backend::SPIRV::GraphicsPushConstantsWithWindows push{
                .base = Shader::Backend::SPIRV::MakeGraphicsPushConstants(
                    push_state.rescaling_masks, std::bit_cast<float>(push_state.down_factor_bits),
                    Shader::Backend::SPIRV::NO_ATTACHMENT_READS, push_state.render_area),
                .pointer_windows = push_state.pointer_windows,
            };
            encoder->setVertexBytes(&push, PushConstantsSize(push_state),
                                    BindingMap::VERTEX_PUSH_CONSTANT_INDEX);
        }
    }

    if (d24_equal_depth_tex != nullptr) {
        encoder->setFragmentTexture(d24_equal_depth_tex, 0);
    }

    size_t addr_idx = 0;
    for (uint32_t bits = stream_mask; bits != 0; bits &= bits - 1) {
        // Do NOT zero the guest's streams for geometry emulated draws. It looks
        // right, the emulated stage should only read the emitted vertices, but it
        // brought the screen-wide smeared geometry straight back: it does read them.
        const uint32_t slot = BindingMap::VERTEX_BUFFER_BASE + static_cast<uint32_t>(std::countr_zero(bits));
        const uint64_t addr = stream_addrs[addr_idx++];
        // Metal 4 has no offset-only rebind, the binding IS a GPU address.
        if (cache.vertex_addr[slot] != addr) {
            cache.vertex_addr[slot] = addr;
            encoder->setVertexAddress(addr, slot);
        }
    }
    return encoder;
}

/// Indices the draw reads
uint32_t IndexCount(const IndexBufferBinding& binding, const DrawParams& params) {
    return binding.converted ? binding.num_indices : params.num_vertices;
}

/// Where the first one is in the index buffer
uint32_t IndexOffset(const IndexBufferBinding& binding, const DrawParams& params) {
    if (binding.converted || binding.first_index_baked) {
        return binding.offset;
    }
    return binding.offset + params.first_index * (binding.type == MTL::IndexTypeUInt32 ? 4u : 2u);
}

} // Anonymous namespace

void RasterizerMetal::TakeBlockChanges() {
    IR::MaxwellFrontend& frontend = maxwell3d->draw_manager->IrFrontend();
    if (frontend.HasChanges()) {
        VideoCommon::Dirty::AddChanges(*maxwell3d, frontend.TakeChanges(), GROUP_FLAGS, 0);
    }
}

void RasterizerMetal::Draw(bool is_indexed, uint32_t instance_count) {
    if (!maxwell3d) {
        return;
    }
    TakeBlockChanges();
    DrawImpl(is_indexed, instance_count, nullptr);
}

/// Metal has no multi-draw, so the count becomes a loop over the stride.
bool RasterizerMetal::DrawIndirect() {
    if (!maxwell3d) {
        return true;
    }
    TakeBlockChanges();
    const Tegra::Engines::DrawManager::IndirectParams& params =
        maxwell3d->draw_manager->GetIndirectParams();
    if (ir_draw->transform_feedback->enable != 0 && Metal::Options::TransformFeedback()) {
        // Transform feedback capture runs as compute and needs concrete vertex counts on the CPU.
        return false;
    }
    if (gpu_memory) {
        gpu_memory->FlushCaching();
    }
    if (UpdateRenderTargets(/*is_clear=*/false, ClearAspects{})) {
        UpdatePipelineState();
        const GraphicsPipeline* const pipeline = m_pipeline_cache.CurrentGraphicsPipeline();
        if (pipeline != nullptr && pipeline->VtgParams() != nullptr) {
            const bool gpu_arguments = pipeline->CanDrawVtgIndirect() && !params.is_byte_count &&
                                       !params.is_indexed && !params.include_count &&
                                       params.max_draw_counts == 1 &&
                                       m_buffer_cache_runtime.GetIndexPass().HasVtgIndirect();
            if (!gpu_arguments) {
                // Fall back to macro HLE CPU readback so indexed/multi/first-time/byte-count
                // indirect draws run through normal Draw() instead of being dropped.
                return false;
            }
        }
    }
    // buffer/offset stay null here: GetDrawIndirectBuffer reads channel state
    // only the buffer cache update inside DrawImpl fills in.
    IndirectDraw indirect{
        .buffer = nullptr,
        .offset = 0,
        .stride = static_cast<uint32_t>(params.stride),
        .count = static_cast<uint32_t>(params.max_draw_counts),
        .instance_mask = params.instance_mask,
    };
    // The real count lives in a second buffer the GPU writes this frame, so it
    // must NOT be read on the CPU (that gives last frame's value). DrawImpl
    // resolves it on the GPU via IndexPass::PatchIndirectCount.
    indirect.include_count = params.include_count;
    indirect.is_byte_count = params.is_byte_count;
    if (indirect.count == 0) {
        return true;
    }

    m_buffer_cache.SetDrawIndirect(&params);
    DrawImpl(params.is_indexed, 1, &indirect);
    m_buffer_cache.SetDrawIndirect(nullptr);
    return true;
}

void RasterizerMetal::DrawImpl(bool is_indexed, uint32_t instance_count, const IndirectDraw* indirect) {
    if (!PrepareDrawTargets()) {
        return;
    }
    DrawContext draw;
    draw.is_indexed = is_indexed;
    draw.instance_count = instance_count;
    draw.guest_indirect = indirect;
    if (!SelectDrawPipeline(draw) || !TestDrawPredicate(draw)) {
        return;
    }
    const uint64_t bind_tick = BeginDrawBindings(draw);
    VideoCommon::Coherence::ScopedDependencyCommand dep_cmd;
    if (m_coherence_manager.DependenciesEnabled()) [[unlikely]] {
        dep_cmd.BeginTentative(&m_coherence_manager.Dependencies(),
                      VideoCommon::Coherence::CommandDescriptor{
                          .kind = indirect != nullptr ? VideoCommon::Coherence::CommandClass::DrawIndirect
                                                      : VideoCommon::Coherence::CommandClass::Draw,
                          .tick = bind_tick,
                          .mapping_gen = m_coherence_manager.MappingGeneration(),
                          .gpu_mapping_gen = gpu_memory ? gpu_memory->MappingGeneration() : 0,
                      });
    }
    m_scheduler.DeferBoundaryFlush(true);
    SCOPE_EXIT {
        m_scheduler.DeferBoundaryFlush(false);
    };
    if (!BindDrawResources(draw)) {
        return;
    }
    if (!ResolveDrawIndices(draw)) {
        return;
    }
    ResolveVertexStreams(draw);
    ResolveDrawState(draw);
    if (!RecordDrawCaptures(draw) || !ResolveIndirectDraw(draw)) {
        return;
    }
    // A stage that wanted an argument buffer and did not get one cannot be
    // drawn: the encoder still holds the previous draw's buffer, so the draw
    // would sample another object's resources.
    if (std::ranges::any_of(draw.stages,
                            [](const StageResources& stage) { return stage.resources_failed; })) {
        static std::atomic<uint32_t> skipped{0};
        const uint32_t count = ++skipped;
        if (std::has_single_bit(count)) {
            LOG_WARNING(Render_Metal, "Skipped {} draw(s): argument buffer allocation failed",
                        count);
        }
        return;
    }
    if (!ResolveDrawPredicate(draw)) {
        return;
    }
    // AFTER all early returns (XFB discard, geometry failure, zero indirect count, resource
    // failure) so Dirty::Viewports is never cleared on a dropped draw and skipped draws pay zero
    // viewport work.
    if (!UpdateDrawViewports(draw)) {
        return;
    }
    // Open the pass now that every upload is recorded, so the encoder is still
    // current when this draw runs. Must stay BELOW the indirect-argument
    // resolution above: MakeByteCountDrawArgs and PatchIndirectCount both need
    // a compute encoder, which closes the render one, so opening the pass first
    // left every DrawIndirectCount and DrawIndirectByteCount draw with a null
    // CurrentRender() and dropped it on the worker.
    OpenDrawPass(draw);
    UpdateDynamicState(draw);
    UpdatePushConstants(draw);
    if (IR::GetMode() == IR::Mode::Verify) [[unlikely]] {
        VerifyDrawContext(draw);
    }
    RecordDraw(draw);
    dep_cmd.Commit();
    m_scheduler.DeferBoundaryFlush(false);
    FinishDraw(draw, bind_tick);
}

bool RasterizerMetal::PrepareDrawTargets() {
    CommitPendingReadbacks();
    // Read per draw: it toggles around the objects a title tests for visibility.
    m_zpass_enabled = ir_draw->raster->count_samples != 0;
    if (m_zpass_enabled && !m_occlusion_used) {
        m_occlusion_used = true;
    }

    FlushWork();
    m_gpu.TickWork();
    // Guest writes are coalesced in the invalidate accumulator; undrained, a
    // draw can be served from a buffer whose guest memory was overwritten.
    if (gpu_memory) {
        gpu_memory->FlushCaching();
    }

    // Attachment formats are part of the pipeline key.
    if (!UpdateRenderTargets(false, ClearAspects{})) {
        DROP_DRAW("render targets could not be resolved");
        return false;
    }
    UpdatePipelineState();

    if (m_has_render_pass && m_render_pass.incomplete) {
        // The pass lost a declared attachment (see RenderPassState::incomplete)
        // so the pipeline's attachment formats no longer match it. The mismatch
        // was observed writing into the previously open pass's tile memory.
        static std::atomic<uint64_t> skipped{0};
        const uint64_t count = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1 || count % 10000 == 0) {
            LOG_WARNING(Render_Metal, "Skipped {} draw(s): incomplete render pass", count);
        }
        return false;
    }
    return true;
}

bool RasterizerMetal::SelectDrawPipeline(DrawContext& draw) {
    ++m_frame_draws;
    struct SkipCheckCtx {
        RasterizerMetal* self;
        const IndirectDraw* indirect;
    } skip_ctx{this, draw.guest_indirect};
    // Evaluated only on a pipeline cache miss (or unbuilt pipeline), never on cache hits.
    // Checking before QueueGraphicsPipeline avoids the work-steal race where a worker claims
    // a non-skippable draw and forces the GPU thread to wait for its PSO compile.
    const auto can_skip_draw = [](void* raw) -> bool {
        const SkipCheckCtx* ctx = static_cast<const SkipCheckCtx*>(raw);
        RasterizerMetal* self = ctx->self;
        const IR::DrawBlocks& blocks = *self->ir_draw;
        if (blocks.transform_feedback->enable != 0 || blocks.raster->discard != 0) {
            return false;
        }
        // A handful of vertices without depth is almost always a full-screen pass building a
        // texture later draws sample: skipping it corrupts them instead of delaying an object
        // by a frame. Same rule as Vulkan's ShouldWaitForAsyncPipeline.
        const bool is_3d_or_large_draw =
            blocks.targets->depth_format != VideoCore::Surface::PixelFormat::Invalid ||
            ctx->indirect != nullptr || blocks.command.args.count > 6;
        if (!is_3d_or_large_draw) {
            return false;
        }
        std::scoped_lock lock{self->m_texture_cache.mutex};
        return self->m_texture_cache.RenderTargetsDrawnBefore();
    };
    GraphicsPipeline* const pipeline =
        m_pipeline_cache.CurrentGraphicsPipeline(can_skip_draw, &skip_ctx);
    if (pipeline == nullptr && m_pipeline_cache.SkippedUnfinished()) {
        ++m_frame_skipped_draws;
        return false;
    }
    if (pipeline == nullptr) {
        static std::atomic<uint64_t> skipped{0};
        const uint64_t count = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1 || count % 10000 == 0) {
            LOG_WARNING(Render_Metal, "Skipped {} draw(s): no usable pipeline", count);
        }
        return false;
    }
    // Same as DispatchCompute(): flush prior encoded work before queuing a required draw
    // whose pipeline is still compiling so earlier occlusion queries/fences don't stall behind it.
    if (!pipeline->IsBuilt()) {
        m_scheduler.Flush();
    }
    draw.pipeline = pipeline;
    draw.geometry = pipeline->GeometryParams();
    draw.vtg = pipeline->VtgParams();
    if (draw.geometry != nullptr && draw.geometry->xfb_only) {
        draw.xfb_capture = draw.geometry;
        draw.geometry = nullptr;
    }

    const IndirectDraw* const indirect = draw.guest_indirect;
    draw.vtg_xfb = draw.vtg != nullptr && draw.vtg->xfb_enabled &&
                   ir_draw->transform_feedback->enable != 0 && Metal::Options::TransformFeedback();
    draw.discard_with_vertex_writes =
        pipeline->IsRasterizerDiscard() && pipeline->HasVertexStorageWrites();
    if (pipeline->IsRasterizerDiscard() && draw.xfb_capture == nullptr && !draw.vtg_xfb &&
        !draw.discard_with_vertex_writes) {
        // Culling both faces produces no fragments and Metal has no cull mode
        // for it. NOT dropped for a capture draw or vertex storage writes.
        DROP_DRAW("rasterizer discard (cull both faces), no xfb capture");
        return false;
    }

    draw.vtg_gpu_indirect = draw.vtg != nullptr && indirect != nullptr && !draw.is_indexed &&
                            !indirect->include_count && !indirect->is_byte_count &&
                            indirect->count == 1;
    if (draw.vtg != nullptr && indirect != nullptr && !draw.vtg_gpu_indirect) {
        static std::atomic<uint32_t> warned{0};
        if (warned++ < 8) {
            LOG_WARNING(Render_Metal,
                        "Unsupported indirect draw variant with emulated geometry stage");
        }
        return false;
    }
    return true;
}

bool RasterizerMetal::TestDrawPredicate(DrawContext& draw) {
    if (m_gpu_predicate.active && m_gpu_predicate.engine == maxwell3d) {
        if (m_gpu_predicate.cpu_resolved) {
            if (!m_gpu_predicate.cpu_result) {
                return false;
            }
        } else if (!m_gpu_predicate.from_buffer && m_scheduler.IsFree(m_gpu_predicate.wait_tick)) {
            if (!EvaluateGpuPredicateOnCpu()) {
                return false;
            }
        } else if (draw.guest_indirect != nullptr || draw.vtg != nullptr ||
                   draw.xfb_capture != nullptr) {
            if (!EvaluateGpuPredicateOnCpu()) {
                return false;
            }
        } else {
            // Ensure the pass/compute that wrote the visibility slots or predicate buffer
            // is in a strictly earlier submission so RecordUploadCompute on
            // mtl4_upload_encoder reads finalized data without closing this draw's TBDR pass.
            if (m_gpu_predicate.wait_tick >= m_scheduler.CurrentTick()) {
                m_scheduler.Flush();
            }
            draw.use_gpu_predicate = true;
        }
    }
    return true;
}

uint64_t RasterizerMetal::BeginDrawBindings(const DrawContext& draw) {
    const IndirectDraw* const indirect = draw.guest_indirect;
    if (indirect != nullptr && indirect->include_count && m_scheduler.HasWrittenBuffers() &&
        (!m_has_render_pass || !m_scheduler.IsCurrentRenderPass(m_render_pass))) {
        // Commit prior occlusion/compute writes at this render-pass boundary so every
        // DrawIndirectCount in the upcoming pass can patch on the upload compute encoder
        // without breaking the active TBDR render pass.
        m_scheduler.Flush();
    }

    m_buffer_cache_runtime.ResetDrawBindings();

    // A flush between binding and recording would leave this draw's buffer usage marked
    // under the previous submission, and a reordered upload could then run before it.
    if (m_has_render_pass) {
        m_scheduler.FlushIfPassBoundaryDue(m_render_pass);
    }
    // The shared buffer cache marks vertex buffer usage only for dirty streams. Vulkan
    // dirties them for every new command buffer, so a new submission does the same here.
    const uint64_t bind_tick = m_scheduler.CurrentTick();
    if (bind_tick != m_vertex_usage_tick) {
        m_vertex_usage_tick = bind_tick;
        Tegra::Engines::Maxwell3D::DirtyState::Flags& flags = maxwell3d->dirty.flags;
        flags[VideoCommon::Dirty::VertexBuffers] = true;
        for (uint32_t index = VideoCommon::Dirty::VertexBuffer0;
             index <= VideoCommon::Dirty::VertexBuffer31; ++index) {
            flags[index] = true;
        }
    }
    return bind_tick;
}

bool RasterizerMetal::BindDrawResources(DrawContext& draw) {
    const IR::DrawArgs& args = ir_draw->command.args;
    draw.params = MakeDrawParams(args, draw.instance_count);
    if (draw.vtg != nullptr) {
        VtgStageBindings& bindings = draw.vtg_bindings;
        bindings.is_indexed = draw.is_indexed;
        bindings.is_indirect = draw.vtg_gpu_indirect;
        bindings.indirect_instance_mask =
            draw.vtg_gpu_indirect ? draw.guest_indirect->instance_mask : 0xFFFFFFFFu;
        bindings.vertex_count = args.count;
        bindings.instance_count = draw.instance_count;
        bindings.base_vertex = draw.is_indexed ? static_cast<uint32_t>(args.base_vertex) : args.first;
        bindings.first_index = draw.is_indexed ? args.first : 0;
        bindings.base_instance = args.base_instance;
        bindings.index_bytes = draw.is_indexed ? IR::IndexBytes(args.index_format) : 0;
    }

    const uint64_t alias_syncs = m_texture_cache.AliasSyncCount();
    GraphicsPipeline* active_pipeline = draw.pipeline;
    ConfigureGraphicsResources(*draw.pipeline, draw.is_indexed, draw.stages,
                               /*descriptors_synced=*/true,
                               draw.vtg != nullptr ? &draw.vtg_bindings : nullptr,
                               &active_pipeline);
    if (active_pipeline == nullptr) {
        return false;
    }
    if (active_pipeline != draw.pipeline) [[unlikely]] {
        draw.pipeline = active_pipeline;
        draw.geometry = draw.pipeline->GeometryParams();
        draw.vtg = draw.pipeline->VtgParams();
        draw.xfb_capture = nullptr;
        if (draw.geometry != nullptr && draw.geometry->xfb_only) {
            draw.xfb_capture = draw.geometry;
            draw.geometry = nullptr;
        }
    }
    // Vulkan fills the sampled views first and prepares the render targets after, so a
    // target is always newer than the aliases this draw reads. Here the targets were
    // prepared first, and syncing a sampled alias (a padded twin) stamped it newer than
    // the target this draw is about to write: the next read of the alias skipped the copy
    // and saw stale texels. TOTK lost its shadows in rectangles on a resolution switch.
    // Re-marking the targets restores Vulkan's order without rebuilding anything. Only an
    // alias synced for this draw can be stamped newer than a target.
    if (m_texture_cache.AliasSyncCount() != alias_syncs) {
        std::scoped_lock lock{m_texture_cache.mutex};
        if (!maxwell3d->dirty.flags[VideoCommon::Dirty::RenderTargets]) {
            m_texture_cache.UpdateRenderTargets(false);
        }
    }

    // What gl_BaseVertex and gl_BaseInstance read in capture and geometry kernels.
    m_capture_draw_base = {draw.params.base_vertex, draw.params.base_instance};
    return true;
}

bool RasterizerMetal::ResolveDrawIndices(DrawContext& draw) {
    const IR::DrawArgs& draw_args = ir_draw->command.args;
    const Maxwell3D::Regs::PrimitiveTopology topology = GuestTopology(draw_args.topology);
    // A submission with four render encoders on a 1024x1024 depth target ran 45
    // SECONDS at 100% GPU, which is not slow, that is a draw asking for work
    // that cannot finish. The counts come straight from guest registers and
    // that same session showed index data landing far outside anything the
    // bound streams hold.
    if (draw.params.num_vertices == 0 && draw.guest_indirect == nullptr) {
        if (draw.vtg != nullptr && !draw.is_indexed && !draw.vtg->has_largest_draw) {
            // A zero-vertex fallback from DrawArraysIndirect (e.g. culled GPU emitters)
            // would otherwise leave has_largest_draw == false forever, causing a
            // synchronous ReadBlock() -> Scheduler::Wait() stall on every frame.
            draw.vtg->largest_draw = (std::max<uint64_t>)(draw.vtg->largest_draw, 256u);
            draw.vtg->has_largest_draw = true;
        }
        if (draw.geometry != nullptr || draw.xfb_capture != nullptr) {
            static std::atomic<uint32_t> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_WARNING(Render_Metal,
                            "geometry/xfb draw dropped: zero CPU vertex count (indexed={} "
                            "topology={} index_count={})",
                            draw.is_indexed, static_cast<uint32_t>(draw_args.topology), draw_args.count);
            }
        }
        DROP_DRAW("zero CPU vertex count");
        return false;
    }

    // Non-indexed fans, polygons and line loops. The shared buffer cache only
    // generates indices for Quads and QuadStrip, so the rest get expanded here.
    if (draw.vtg == nullptr) {
        if (!draw.is_indexed && NeedsIndexConversion(topology) &&
            !m_buffer_cache_runtime.GetIndexBinding().converted) {
            if (!m_buffer_cache_runtime.BindGeneratedIndexBuffer(topology, draw_args.first,
                                                                 draw_args.count)) {
                DROP_DRAW("generated index buffer rejected");
                return false;
            }
        }

        const IndexBufferBinding& converted = m_buffer_cache_runtime.GetIndexBinding();
        if (converted.converted) {
            draw.params.is_indexed = true;
            draw.params.num_vertices = converted.num_indices;
            draw.params.first_index = 0;
            if (converted.folds_base_vertex) {
                draw.params.base_vertex = 0;
            }
        }
        if (draw.params.is_indexed && !converted.valid) {
            if (draw.geometry != nullptr || draw.xfb_capture != nullptr) {
                static std::atomic<uint32_t> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                    LOG_WARNING(Render_Metal,
                                "geometry/xfb draw dropped: invalid index binding (converted={} "
                                "topology={} count={} format={})",
                                converted.converted, static_cast<uint32_t>(draw_args.topology),
                                draw.params.num_vertices, static_cast<uint32_t>(draw_args.index_format));
                }
            }
            return false;
        }
    }
    // Copied out because the command runs on the worker thread, after the cache
    // has moved on.
    draw.index_binding = m_buffer_cache_runtime.GetIndexBinding();
    return true;
}

void RasterizerMetal::ResolveVertexStreams(DrawContext& draw) {
    // Only the slots this pipeline's descriptor reads may be bound: the binding
    // array persists between draws, so an untouched slot can still hold a
    // buffer from an unrelated draw that has since been destroyed.
    draw.enabled_vertex_slots = draw.pipeline->EnabledVertexSlots();
    // Up to the last slot the pipeline reads, for the capture kernels.
    const std::span<const BufferBinding> all = m_buffer_cache_runtime.GetVertexBindings();
    draw.vertex_bindings = all.first(std::min<size_t>(
        all.size(), static_cast<size_t>(std::bit_width(draw.enabled_vertex_slots))));
    // Pack enabled vertex streams as a bitmask + flat GPU address array (half the
    // size of {uint64_t, uint8_t} structs due to padding) so more draws fit per CommandChunk.
    const uint64_t null_buffer_addr = m_buffer_cache_runtime.GetNullBufferAddress();
    // Metal has 31 buffer slots and the buffer cache offers 33 bindings, so anything
    // past the limit is dropped. The pipeline's vertex descriptor is clamped the same way.
    constexpr size_t MAX_VERTEX_SLOTS =
        BindingMap::MAX_BUFFER_SLOTS - BindingMap::VERTEX_BUFFER_BASE;
    const bool has_constant = draw.pipeline->State().uses_constant_attributes;
    const uint32_t constant_binding = draw.pipeline->State().constant_binding;
    for (uint32_t bits = draw.enabled_vertex_slots; bits != 0; bits &= bits - 1) {
        const uint32_t index = static_cast<uint32_t>(std::countr_zero(bits));
        if (index >= std::min(draw.vertex_bindings.size(), MAX_VERTEX_SLOTS)) {
            break;
        }
        // A constant attribute slot always reads the zero buffer.
        const bool is_constant_slot = has_constant && index == constant_binding;
        const BufferBinding& binding = draw.vertex_bindings[index];
        const uint64_t addr = (!is_constant_slot && binding.buffer != nullptr)
                             ? (binding.gpu_address + binding.offset)
                             : null_buffer_addr;
        if (addr != 0) {
            draw.vertex_stream_mask |= 1u << index;
            draw.vertex_stream_addrs.push_back(addr);
        }
    }
}

void RasterizerMetal::ResolveDrawState(DrawContext& draw) {
    const IR::Topology topology = ir_draw->command.args.topology;
    // What the rasterizer gets
    draw.topology = draw.vtg != nullptr
                        ? GeometryTopology(draw.vtg->geometry_bindings.output_topology)
                        : topology;
    // An expanded topology is drawn as whatever its generated indices describe,
    // not as whatever PrimitiveTopology() would fall back to.
    if (draw.geometry != nullptr) {
        draw.primitive = MTL::PrimitiveTypeTriangle;
    } else if (draw.vtg == nullptr && NeedsIndexConversion(GuestTopology(topology))) {
        draw.primitive = ConvertedPrimitive(GuestTopology(topology));
    } else {
        draw.primitive = IrToMTL::PrimitiveTopology(draw.topology);
    }
    draw.raster = MakeRasterState(*ir_draw->raster);

    if (!draw.discard_with_vertex_writes) {
        draw.depth_stencil_state = MakeDepthStencilState(
            *ir_draw->depth_stencil, m_render_pass.depth_stencil.texture != nullptr,
            m_render_pass.depth_stencil.has_stencil);
    }
    DepthStencilState state = draw.depth_stencil_state;
    if (draw.pipeline->State().d24_frag_depth_equal && !state.depth_write &&
        state.depth_compare == MTL::CompareFunctionEqual &&
        m_render_pass.depth_stencil.texture != nullptr) {
        const CompactStageInfo* const fs_info = draw.pipeline->StageInfo(PipelineStage::Fragment);
        if (fs_info != nullptr && fs_info->stores_frag_depth) {
            state.depth_compare = MTL::CompareFunctionAlways;
            draw.d24_equal_depth_tex = m_render_pass.depth_stencil.texture;
        }
    }
    draw.depth_stencil = m_pipeline_cache.GetDepthStencilCache().Get(state);
}

bool RasterizerMetal::RecordDrawCaptures(DrawContext& draw) {
    if (ir_draw->transform_feedback->enable != 0) {
        BeginOrSyncXfbSession();
        // With the capture off the guest's feedback buffers keep what they had.
        const bool xfb_disabled = !Metal::Options::TransformFeedback();
        if (!xfb_disabled && draw.xfb_capture != nullptr && draw.guest_indirect == nullptr) {
            RecordXfbCapture(*draw.pipeline, *draw.xfb_capture,
                             GuestTopology(ir_draw->command.args.topology), draw.params.is_indexed,
                             draw.params.num_vertices, draw.params.first_index,
                             draw.params.base_vertex, draw.instance_count, draw.stages,
                             draw.vertex_bindings, draw.enabled_vertex_slots);
        } else if (!xfb_disabled && draw.xfb_capture != nullptr) {
            // Never silent: a guest captures once per mesh change and consumes
            // for hundreds of frames, so one skipped batch starves all of them.
            LOG_WARNING(Render_Metal, "XFB capture SKIPPED: indirect draw");
        }
    } else {
        m_xfb_session_active = false;
    }

    // Recorded before rasterizer-discard exit so combined Geometry Shader + XFB
    // runs its VS+GS compute stages and compacts emitted vertices into XFB buffers
    // entirely on the GPU without any CPU readback.
    if (draw.vtg != nullptr) {
        if (!RecordVtgDispatch(*draw.pipeline, *draw.vtg, draw.vtg_bindings, draw.stages,
                               draw.vtg_dispatch)) {
            return false;
        }
        if (draw.vtg_xfb) {
            GatherVtgXfb(*draw.vtg, draw.vtg_bindings);
        }
    }

    if (draw.pipeline->IsRasterizerDiscard() &&
        (!draw.discard_with_vertex_writes || draw.vtg != nullptr)) {
        if (m_buffer_cache.HasSparseWrites()) {
            std::scoped_lock lock{m_buffer_cache.mutex};
            m_buffer_cache.CopySparseWrites();
        }
        DROP_DRAW("rasterizer discard after xfb capture (capture-only draw)");
        return false;
    }

    if (draw.vtg != nullptr) {
        // From here it is an ordinary draw of what the kernels write
        const VtgDispatch& dispatch = draw.vtg_dispatch;
        draw.params = DrawParams{
            .base_instance = 0,
            .num_instances = 1,
            .base_vertex = 0,
            .num_vertices = dispatch.index_count,
            .first_index = 0,
            .is_indexed = true,
        };
        draw.enabled_vertex_slots = 0;
        draw.vertex_stream_mask = 0;
        draw.vertex_stream_addrs.clear();
        draw.index_binding = IndexBufferBinding{
            .buffer = dispatch.index_buffer,
            .gpu_address = dispatch.index_gpu_address,
            .offset = dispatch.index_offset,
            .type = MTL::IndexTypeUInt32,
            .valid = true,
            .num_indices = dispatch.index_count,
            .converted = false,
            .folds_base_vertex = false,
        };
    }
    return true;
}

bool RasterizerMetal::ResolveIndirectDraw(DrawContext& draw) {
    IndirectDraw& indirect_draw = draw.indirect;
    if (draw.guest_indirect != nullptr) {
        indirect_draw = *draw.guest_indirect;
    }
    if (draw.vtg != nullptr && draw.vtg_dispatch.indirect_draw_buffer != nullptr) {
        indirect_draw = IndirectDraw{
            .buffer = draw.vtg_dispatch.indirect_draw_buffer,
            .offset = draw.vtg_dispatch.indirect_draw_offset,
            .stride = 5 * sizeof(uint32_t),
            .include_count = false,
            .is_byte_count = false,
            .count = 1,
        };
    } else if (draw.guest_indirect != nullptr) {
        // Resolved only now: ConfigureGraphicsResources ran the buffer
        // cache update, which gives the indirect binding its buffer id.
        std::scoped_lock lock{m_buffer_cache.mutex};
        const auto [indirect_buffer, indirect_offset] = m_buffer_cache.GetDrawIndirectBuffer();
        if (indirect_buffer == nullptr || indirect_buffer->Handle() == nullptr) {
            DROP_DRAW("indirect buffer could not be resolved");
            return false;
        }
        indirect_draw.buffer = indirect_buffer->Handle();
        indirect_draw.offset = indirect_offset;

        if (indirect_draw.is_byte_count) {
            // The "indirect buffer" IS the counter, not draw arguments.
            const PatchedIndirect args =
                m_buffer_cache_runtime.GetIndexPass().MakeByteCountDrawArgs(
                    indirect_draw.buffer, indirect_draw.offset, indirect_draw.stride);
            if (!args.valid) {
                return false;
            }
            indirect_draw.buffer = args.buffer;
            indirect_draw.offset = args.offset;
            indirect_draw.stride = args.stride;
            indirect_draw.count = 1;
        } else if (indirect_draw.include_count) {
            // Metal encodes one command per entry and cannot take a count
            // buffer, so every allowed entry is encoded and the ones past the
            // real count are rewritten to draw nothing.
            const auto [count_buffer, count_offset] = m_buffer_cache.GetDrawIndirectCount();
            if (count_buffer != nullptr && count_buffer->Handle() != nullptr) {
                const bool use_upload = !m_scheduler.IsBufferWritten(indirect_draw.buffer) &&
                                        !m_scheduler.IsBufferWritten(count_buffer->Handle());
                const PatchedIndirect patched =
                    m_buffer_cache_runtime.GetIndexPass().PatchIndirectCount(
                        indirect_draw.buffer, indirect_draw.offset, indirect_draw.stride,
                        indirect_draw.count, count_buffer->Handle(), count_offset, draw.is_indexed,
                        use_upload);
                if (patched.valid) {
                    indirect_draw.buffer = patched.buffer;
                    indirect_draw.offset = patched.offset;
                    indirect_draw.stride = patched.stride;
                } else if (gpu_memory != nullptr) {
                    const Tegra::Engines::DrawManager::IndirectParams& params =
                        maxwell3d->draw_manager->GetIndirectParams();
                    const uint32_t count = gpu_memory->Read<uint32_t>(params.count_start_address);
                    indirect_draw.count = (std::min)(count, indirect_draw.count);
                }
            }
        }
        if (indirect_draw.count == 0) {
            DROP_DRAW("indirect draw count is zero");
            return false;
        }
    }
    return true;
}

bool RasterizerMetal::ResolveDrawPredicate(DrawContext& draw) {
    if (!draw.use_gpu_predicate) {
        return true;
    }
    DrawParams params = draw.params;
    if (params.is_indexed) {
        params.num_vertices = IndexCount(draw.index_binding, params);
    }
    if (params.num_vertices == 0 || params.num_instances == 0) {
        return false;
    }
    const PatchedIndirect args = MakePredicatedDraw(params);
    if (!args.valid) {
        return EvaluateGpuPredicateOnCpu();
    }
    if (params.is_indexed) {
        // The arguments have no first index
        draw.index_binding.offset = IndexOffset(draw.index_binding, params);
    }
    draw.indirect = IndirectDraw{
        .buffer = args.buffer,
        .offset = args.offset,
        .stride = args.stride,
        .include_count = false,
        .is_byte_count = false,
        .count = 1,
    };
    return true;
}

PatchedIndirect RasterizerMetal::MakePredicatedDraw(const DrawParams& params) {
    const GpuPredicate& predicate = m_gpu_predicate;
    uint32_t flags = params.is_indexed ? 16u : 0u;
    MTL::Buffer* source = m_visibility_buffer.get();
    uint32_t source_offset = 0;
    if (predicate.from_buffer) {
        flags |= 32u;
        if (!ResolveBufferPredicate(source, source_offset)) {
            return {};
        }
    } else {
        if (predicate.a_from_gpu) {
            flags |= 1u | (predicate.a_is_64bit ? 2u : 0u);
        }
        if (predicate.b_from_gpu) {
            flags |= 4u | (predicate.b_is_64bit ? 8u : 0u);
        }
    }
    const auto metal_conditional_mode = [](VideoCommon::IR::Predicate::Mode mode) noexcept -> uint32_t {
        switch (mode) {
        case VideoCommon::IR::Predicate::Mode::Conditional:
            return 2u;
        case VideoCommon::IR::Predicate::Mode::IfEqual:
            return 3u;
        case VideoCommon::IR::Predicate::Mode::IfNotEqual:
            return 4u;
        case VideoCommon::IR::Predicate::Mode::Disabled:
        default:
            return 0u;
        }
    };
    const ConditionalDrawParams arguments{
        .a_cpu_value = predicate.a_cpu_value,
        .b_cpu_value = predicate.b_cpu_value,
        .mode = metal_conditional_mode(predicate.mode),
        .flags = flags,
        .a_first_slot = static_cast<uint32_t>(predicate.a_first_slot % VISIBILITY_SLOTS),
        .a_slot_count = static_cast<uint32_t>(predicate.a_end_slot - predicate.a_first_slot),
        .b_first_slot = static_cast<uint32_t>(predicate.b_first_slot % VISIBILITY_SLOTS),
        .b_slot_count = static_cast<uint32_t>(predicate.b_end_slot - predicate.b_first_slot),
        .vis_mask = VISIBILITY_SLOTS - 1u,
        .draw_count = params.num_vertices,
        .num_instances = params.num_instances,
        .base_vertex = params.base_vertex,
        .base_instance = params.base_instance,
    };
    const PatchedIndirect result = m_buffer_cache_runtime.GetIndexPass().MakeConditionalDrawArgs(
        source, arguments, source_offset);
    if (!result.valid || predicate.from_buffer) {
        return result;
    }
    // The slots the GPU reads stay in use until then
    const uint64_t tick = m_scheduler.CurrentTick();
    const auto hold = [&](uint64_t first, uint64_t end) {
        for (uint64_t slot = first; slot < end; ++slot) {
            uint64_t& slot_tick = m_visibility_slot_tick[static_cast<uint32_t>(slot % VISIBILITY_SLOTS)];
            slot_tick = std::max(slot_tick, tick);
        }
    };
    if (predicate.a_from_gpu) {
        hold(predicate.a_first_slot, predicate.a_end_slot);
    }
    if (predicate.b_from_gpu) {
        hold(predicate.b_first_slot, predicate.b_end_slot);
    }
    return result;
}

bool RasterizerMetal::UpdateDrawViewports(DrawContext& draw) {
    const IR::ViewportsBlock& viewports = *ir_draw->viewports;
    {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            LOG_INFO(
                Render_Metal,
                "orientation: whole_area={} lower_left={} front_face={} height={} swizzle_y={}",
                viewports.whole_render_area, ir_draw->raster->lower_left_origin != 0,
                static_cast<uint32_t>(ir_draw->raster->front_face), viewports.viewports[0].height,
                static_cast<uint32_t>(viewports.viewports[0].swizzle[1]));
        }
    }
    // D24 depth buffers are promoted to D32F on Apple Silicon: without the offset, decals and
    // shadows that would compare equal in 24-bit Z-fight (matches Vulkan PR #426).
    const ViewportTarget target{
        .width = static_cast<int64_t>(m_render_pass.render_area_width),
        .height = static_cast<int64_t>(m_render_pass.render_area_height),
        .scale = m_texture_cache.IsRescaling() ? videoSettings.resolution_info.up_factor : 1.0f,
        .depth_offset = m_device.SupportsDepth24Stencil8()
                            ? 0.0f
                            : IR::D24CompareOffset(*ir_draw->targets, *ir_draw->depth_stencil),
    };

    Maxwell3D::DirtyState::Flags& dirty = maxwell3d->dirty.flags;
    const bool guest_changed = dirty[Dirty::Viewports] || m_viewports_engine != maxwell3d;
    dirty[Dirty::Viewports] = false;
    m_viewports_engine = maxwell3d;
    const bool only_vertex_writes =
        draw.discard_with_vertex_writes && target.width > 0 && target.height > 0;
    switch (m_viewports.Next(viewports, target, guest_changed, only_vertex_writes)) {
    case ViewportCache::Result::Same:
        return true;
    case ViewportCache::Result::Changed:
        draw.viewports_changed = true;
        return true;
    case ViewportCache::Result::Skip:
        break;
    }
    // A degenerate rect is an encoder error, not an empty draw.
    static std::atomic<uint32_t> skipped{0};
    const uint32_t count = ++skipped;
    if (std::has_single_bit(count)) {
        LOG_WARNING(Render_Metal, "Skipped {} draw(s): every scissor is empty", count);
    }
    return false;
}

void RasterizerMetal::OpenDrawPass(DrawContext& draw) {
    const IR::DepthStencilBlock& depth_stencil = *ir_draw->depth_stencil;
    // What this draw can modify, for the feedback-loop test.
    // Mirrors the pipeline's write masks: an output the shader never stores is masked off.
    if (!draw.discard_with_vertex_writes) {
        draw.written_attachments = WrittenColorAttachments(*draw.pipeline);
        const bool writes_depth = m_render_pass.depth_stencil.texture != nullptr &&
                                  depth_stencil.depth_test != 0 && depth_stencil.depth_write != 0;
        const bool writes_stencil =
            m_render_pass.depth_stencil.has_stencil && depth_stencil.stencil_test != 0;
        if (writes_depth || writes_stencil) {
            draw.written_attachments |= Scheduler::DEPTH_ATTACHMENT_BIT;
        }
    }

    if (m_has_render_pass) {
        ScratchUnwrittenAliases(m_render_pass, draw.written_attachments);
        // Before the descriptor is built: the visibility buffer is named by it,
        // and an encoder opened without one cannot start counting later.
        BeginPassVisibility(m_render_pass);
    }
    if (!draw.discard_with_vertex_writes && m_has_render_pass && m_zpass_enabled &&
        m_render_pass.visibility_buffer != nullptr) {
        // Ensure PassSerial() reflects the pass this draw will actually open before
        // CountingSlot() decides whether to reuse or allocate a new visibility slot.
        m_scheduler.RequestRenderPass(m_render_pass);
        m_visibility_pass_slot = CountingSlot();
    } else {
        m_visibility_pass_slot = NO_VISIBILITY_SLOT;
    }
    draw.visibility_slot = m_visibility_pass_slot;
}

void RasterizerMetal::UpdateDynamicState(DrawContext& draw) {
    const DynamicState state =
        MakeDynamicState(*ir_draw->raster, *ir_draw->depth_stencil, *ir_draw->blend, draw.topology);
    draw.dynamic_changed = !m_dynamic_recorded || m_recorded_dynamic != state;
    if (draw.dynamic_changed) {
        m_dynamic_recorded = true;
        m_recorded_dynamic = state;
    }
}

void RasterizerMetal::UpdatePushConstants(DrawContext& draw) {
    const StageResources& vertex = draw.stages[static_cast<size_t>(PipelineStage::Vertex)];
    const StageResources& fragment = draw.stages[static_cast<size_t>(PipelineStage::Fragment)];
    const CompactStageInfo* const vs_info = draw.pipeline->StageInfo(PipelineStage::Vertex);
    const CompactStageInfo* const fs_info = draw.pipeline->StageInfo(PipelineStage::Fragment);
    const bool vertex_uses_render_area = vs_info != nullptr && vs_info->uses_render_area;
    const bool fragment_uses_render_area = fs_info != nullptr && fs_info->uses_render_area;
    // Under VTG the vertex stage runs as compute and RecordVtgDispatch sends its masks and windows
    const bool vertex_uses_rescaling = vertex.uses_rescaling && draw.vtg == nullptr;
    const bool vertex_uses_pointer_windows =
        draw.vtg == nullptr && vs_info != nullptr && vs_info->uses_pointer_windows;
    const bool fragment_uses_pointer_windows = fs_info != nullptr && fs_info->uses_pointer_windows;
    draw.fragment_push = fragment.reads_attachments || fragment_uses_render_area ||
                         fragment.uses_rescaling || fragment_uses_pointer_windows;
    draw.vertex_push =
        vertex_uses_render_area || vertex_uses_rescaling || vertex_uses_pointer_windows;
    if (!draw.fragment_push && !draw.vertex_push) {
        return;
    }

    DrawPushConstants push{
        .attachment_reads =
            draw.fragment_push ? fragment.attachment_reads : m_recorded_push.attachment_reads,
        .down_factor_bits = std::bit_cast<uint32_t>(
            m_texture_cache.IsRescaling() ? videoSettings.resolution_info.down_factor : 1.0f),
        .render_area = {},
        // Non-VTG Vertex and Fragment share one rescaling mask array; under VTG,
        // vertex_uses_rescaling is false so only Fragment's mask is needed here.
        .rescaling_masks =
            fragment.uses_rescaling ? fragment.rescaling_masks : vertex.rescaling_masks,
        .has_pointer_windows = vertex_uses_pointer_windows || fragment_uses_pointer_windows,
    };
    if (vertex_uses_render_area || fragment_uses_render_area) {
        const uint32_t height = ir_draw->targets->render_height;
        push.render_area[0] = static_cast<float>(ir_draw->targets->render_width);
        push.render_area[1] = static_cast<float>(height);
        if (ir_draw->raster->lower_left_origin != 0) {
            push.render_area[2] = static_cast<float>(
                m_texture_cache.IsRescaling() ? videoSettings.resolution_info.ScaleUp(height)
                                              : height);
            push.render_area[3] = 1.0f;
        }
    }
    const bool windows_changed =
        push.has_pointer_windows && m_recorded_pointer_windows != m_pointer_windows.words;
    draw.push_changed = !m_push_recorded || m_recorded_push != push || windows_changed;
    if (draw.push_changed) {
        m_push_recorded = true;
        m_recorded_push = push;
        if (windows_changed) {
            m_recorded_pointer_windows = m_pointer_windows.words;
        }
    }
}

void RasterizerMetal::RecordDraw(DrawContext& draw) {
    GraphicsPipeline* const pipeline = draw.pipeline;
    MTL::DepthStencilState* const depth_stencil = draw.depth_stencil;
    MTL::Texture* const d24_equal_depth_tex = draw.d24_equal_depth_tex;
    const IndexBufferBinding& index_binding = draw.index_binding;
    const IndirectDraw& indirect_draw = draw.indirect;
    const uint32_t vertex_stream_mask = draw.vertex_stream_mask;
    const uint32_t visibility_slot = draw.visibility_slot;
    // Only pre-resolved GPU addresses, so the worker thread executes zero
    // Objective-C gpuAddress() calls on the hot draw path.
    const StageResources& vertex = draw.stages[static_cast<size_t>(PipelineStage::Vertex)];
    const StageResources& fragment = draw.stages[static_cast<size_t>(PipelineStage::Fragment)];
    const uint64_t vertex_arg_addr = draw.vtg != nullptr
                                    ? draw.vtg_dispatch.vertex_arg_buffer.gpu_address
                                    : vertex.argument_buffer.gpu_address;
    const uint64_t fragment_arg_addr = fragment.argument_buffer.gpu_address;
    const uint64_t vertex_table_arg_addr =
        draw.vtg != nullptr ? 0ull : vertex.table_argument_buffer.gpu_address;
    const uint64_t fragment_table_arg_addr = fragment.table_argument_buffer.gpu_address;

    if (draw.discard_with_vertex_writes) {
        m_frame_had_vertex_storage_writes = true;
    }
    const uint32_t packed_flags =
        (static_cast<uint32_t>(draw.raster.cull_mode) << PACK_CULL_SHIFT) |
        (static_cast<uint32_t>(draw.raster.winding) << PACK_WINDING_SHIFT) |
        (static_cast<uint32_t>(draw.raster.depth_clip) << PACK_DEPTH_CLIP_SHIFT) |
        (static_cast<uint32_t>(draw.raster.fill_mode) << PACK_FILL_SHIFT) |
        (static_cast<uint32_t>(draw.primitive) << PACK_PRIMITIVE_SHIFT) |
        (draw.params.is_indexed ? PACK_IS_INDEXED_BIT : 0u) |
        (index_binding.type == MTL::IndexTypeUInt32 ? PACK_INDEX_U32_BIT : 0u) |
        (vertex.reads_gpu_texture ? PACK_VERTEX_GPU_TEX_BIT : 0u) |
        (draw.fragment_push ? PACK_NEED_FPUSH_BIT : 0u) |
        (draw.vertex_push ? PACK_NEED_VPUSH_BIT : 0u) |
        (m_frame_had_vertex_storage_writes ? PACK_VERTEX_STORAGE_FRAME_BIT : 0u);

    const auto emit_state_and_draw = [&](auto&& record_fn) {
        if (draw.viewports_changed) {
            const ViewportList& list = m_viewports.Recorded();
            if (list.count == 1) {
                record_fn([vp = list.viewports[0], sc = list.scissors[0]](CommandContext& context) {
                    CommandContext::ViewportState& state = context.Viewports();
                    state.viewports[0] = vp;
                    state.scissors[0] = sc;
                    state.count = 1;
                    ++state.generation;
                });
            } else {
                record_fn([list](CommandContext& context) {
                    CommandContext::ViewportState& state = context.Viewports();
                    std::copy_n(list.viewports.begin(), list.count, state.viewports.begin());
                    std::copy_n(list.scissors.begin(), list.count, state.scissors.begin());
                    state.count = list.count;
                    ++state.generation;
                });
            }
        }
        if (draw.dynamic_changed) {
            record_fn([dynamic = m_recorded_dynamic](CommandContext& context) {
                CommandContext::DynamicDrawState& state = context.DynamicState();
                state.stencil_front = dynamic.stencil_front;
                state.stencil_back = dynamic.stencil_back;
                state.depth_bias = dynamic.depth_bias;
                state.blend_color = dynamic.blend_color;
                ++state.generation;
            });
        }
        if (draw.push_changed) {
            record_fn([push = m_recorded_push,
                       windows = m_recorded_pointer_windows](CommandContext& context) {
                CommandContext::PushConstantState& state = context.PushConstants();
                state.fragment_attachment_reads = push.attachment_reads;
                state.down_factor_bits = push.down_factor_bits;
                state.render_area = push.render_area;
                state.rescaling_masks = push.rescaling_masks;
                state.has_pointer_windows = push.has_pointer_windows;
                state.pointer_windows = windows;
                ++state.generation;
            });
        }
        if (indirect_draw.buffer != nullptr) {
            record_fn([pipeline, depth_stencil, packed_flags, visibility_slot, vertex_arg_addr,
                       fragment_arg_addr, vertex_table_arg_addr, fragment_table_arg_addr,
                       vertex_stream_mask, addrs = std::move(draw.vertex_stream_addrs),
                       indirect_draw, index_binding, d24_equal_depth_tex](CommandContext& context) {
                RenderEncoder encoder = ApplyDrawRenderState(
                    context, pipeline, depth_stencil, packed_flags, visibility_slot,
                    vertex_arg_addr, fragment_arg_addr, vertex_table_arg_addr,
                    fragment_table_arg_addr, vertex_stream_mask, addrs, d24_equal_depth_tex);
                if (encoder == nullptr) {
                    return;
                }
                const MTL::PrimitiveType prim =
                    static_cast<MTL::PrimitiveType>((packed_flags >> PACK_PRIMITIVE_SHIFT) & 7u);
                const bool indexed = (packed_flags & PACK_IS_INDEXED_BIT) != 0;
                for (uint32_t entry = 0; entry < indirect_draw.count; ++entry) {
                    const uint32_t at = indirect_draw.offset + entry * indirect_draw.stride;
                    if (indexed) {
                        encoder->drawIndexedPrimitives(prim, index_binding.type,
                                                       index_binding.buffer, index_binding.offset,
                                                       indirect_draw.buffer, at);
                    } else {
                        encoder->drawPrimitives(prim, indirect_draw.buffer, at);
                    }
                }
            });
        } else {
            uint32_t draw_count = draw.params.num_vertices;
            uint64_t index_addr = 0;
            if (draw.params.is_indexed) {
                draw_count = IndexCount(index_binding, draw.params);
                const uint64_t base =
                    index_binding.gpu_address != 0
                        ? index_binding.gpu_address
                        : (index_binding.buffer != nullptr ? index_binding.buffer->gpuAddress()
                                                           : 0ull);
                if (base != 0) {
                    index_addr = base + IndexOffset(index_binding, draw.params);
                }
            }
            record_fn([pipeline, depth_stencil, vertex_arg_addr, fragment_arg_addr,
                       vertex_table_arg_addr, fragment_table_arg_addr, index_addr, draw_count,
                       num_instances = draw.params.num_instances,
                       base_vertex = draw.params.base_vertex,
                       base_instance = draw.params.base_instance, visibility_slot, packed_flags,
                       vertex_stream_mask, addrs = std::move(draw.vertex_stream_addrs),
                       d24_equal_depth_tex](CommandContext& context) {
                RenderEncoder encoder = ApplyDrawRenderState(
                    context, pipeline, depth_stencil, packed_flags, visibility_slot,
                    vertex_arg_addr, fragment_arg_addr, vertex_table_arg_addr,
                    fragment_table_arg_addr, vertex_stream_mask, addrs, d24_equal_depth_tex);
                if (encoder == nullptr || draw_count == 0 || num_instances == 0) {
                    return;
                }
                const MTL::PrimitiveType prim =
                    static_cast<MTL::PrimitiveType>((packed_flags >> PACK_PRIMITIVE_SHIFT) & 7u);
                if ((packed_flags & PACK_IS_INDEXED_BIT) != 0) {
                    if (index_addr != 0) {
                        const MTL::IndexType itype = (packed_flags & PACK_INDEX_U32_BIT) != 0
                                                         ? MTL::IndexTypeUInt32
                                                         : MTL::IndexTypeUInt16;
                        encoder->drawIndexedPrimitives(
                            prim, draw_count, itype, index_addr, num_instances,
                            static_cast<NS::Integer>(static_cast<int32_t>(base_vertex)), base_instance);
                    }
                } else {
                    encoder->drawPrimitives(prim, base_vertex, draw_count, num_instances,
                                            base_instance);
                }
            });
        }
    };

    if (m_has_render_pass) {
        m_scheduler.RecordInRenderPass(m_render_pass, [&](Scheduler& scheduler) {
            emit_state_and_draw(
                [&](auto&& cmd) { scheduler.RecordLocked(std::forward<decltype(cmd)>(cmd)); });
        });
    } else {
        emit_state_and_draw(
            [&](auto&& cmd) { m_scheduler.Record(std::forward<decltype(cmd)>(cmd)); });
    }
}

void RasterizerMetal::FinishDraw(const DrawContext& draw, uint64_t bind_tick) {
    // Once depth is written, the next shader sampling it needs a pass break.
    m_scheduler.MarkPassDrawn(draw.written_attachments, draw.pipeline->HasStorageWrites());
    const uint64_t pass_serial = m_scheduler.PassSerial();
    if (m_pass_marked_rt_serial != pass_serial) {
        m_pass_marked_rt_serial = pass_serial;
        m_pass_marked_rt_mask = 0;
    }
    const uint32_t newly_written = draw.written_attachments & ~m_pass_marked_rt_mask;
    if (newly_written != 0) {
        m_pass_marked_rt_mask |= newly_written;
        // Per image, for TextureCache::CheckFeedbackLoop: only an image this pass
        // wrote can differ from memory when a later draw samples it.
        std::scoped_lock lock{m_texture_cache.mutex};
        m_texture_cache.MarkRenderTargetsWritten(
            newly_written & ~Scheduler::DEPTH_ATTACHMENT_BIT,
            (newly_written & Scheduler::DEPTH_ATTACHMENT_BIT) != 0);
    }
    if (!draw.discard_with_vertex_writes && ir_draw->depth_stencil->depth_write != 0) {
        m_scheduler.MarkDepthWritten();
    }
    if (m_buffer_cache.HasSparseWrites()) {
        std::scoped_lock lock{m_buffer_cache.mutex};
        m_buffer_cache.CopySparseWrites();
    }

    m_last_draw_tick = m_scheduler.CurrentTick();
    if (draw.visibility_slot != NO_VISIBILITY_SLOT &&
        draw.visibility_slot < m_visibility_slot_tick.size()) {
        // Keep the slot's tick >= the submission that actually recorded this counting draw
        // (even if a concurrent NCE thread flushed between CountingSlot and RecordInRenderPass).
        m_visibility_slot_tick[draw.visibility_slot] = m_last_draw_tick;
    }
    // If a concurrent thread flushed between ConfigureGraphicsResources (MarkUsage at bind_tick)
    // and RecordInRenderPass (recorded at m_last_draw_tick), flush now so a later draw's
    // reordered upload in m_last_draw_tick cannot run ahead of this draw.
    if (m_last_draw_tick != bind_tick) [[unlikely]] {
        m_scheduler.Flush();
    }
    ++m_draw_counter;
}

void RasterizerMetal::UpdatePipelineState() {
    if (maxwell3d == nullptr) {
        return;
    }
    Tegra::Engines::Maxwell3D::DirtyState::Flags& dirty = maxwell3d->dirty.flags;
    const IR::DrawBlocks& draw = *ir_draw;
    constexpr size_t GEOMETRY_PROGRAM = 4;
    // Everything the state reads that Dirty::PipelineState does not cover. The topology and
    // some raster state depend on the geometry stage.
    const PipelineStateInputs inputs{
        .engine = maxwell3d,
        .framebuffer = m_current_framebuffer,
        .rt_dirty_generation = m_rt_dirty_generation,
        .topology = draw.command.args.topology,
        .has_geometry_stage = draw.programs->programs[GEOMETRY_PROGRAM] != 0,
    };
    if (!dirty[Dirty::PipelineState] && m_pipeline_state_inputs == inputs) {
        return;
    }
    dirty[Dirty::PipelineState] = false;
    m_pipeline_state_inputs = inputs;

    {
        static std::atomic<bool> said_logic{false};
        static std::atomic<bool> said_provoking{false};
        static std::atomic<bool> said_bounds{false};
        static std::atomic<bool> said_line{false};
        if (draw.blend->logic_op_enable != 0 && !said_logic.exchange(true)) {
            // Apple GPUs can read the attachment in a fragment shader, so this
            // is emulatable - but only in the shared recompiler.
            LOG_WARNING(Render_Metal, "Logic op {} is ignored; Metal has no equivalent",
                        static_cast<uint32_t>(draw.blend->logic_op));
        }
        if (draw.raster->provoking_vertex_last != 0 && !said_provoking.exchange(true)) {
            LOG_WARNING(Render_Metal, "Last-vertex flat shading is ignored; Metal provokes first");
        }
        if (draw.depth_stencil->bounds_test != 0 && !said_bounds.exchange(true)) {
            LOG_WARNING(Render_Metal, "Depth bounds test is ignored; Metal has no equivalent");
        }
        if (draw.raster->line_width > 1.0f && !said_line.exchange(true)) {
            LOG_WARNING(Render_Metal, "Line width {} is ignored; Metal draws one pixel wide",
                        draw.raster->line_width);
        }
    }

    const PipelineBlocks blocks{
        .targets = *draw.targets,
        .raster = *draw.raster,
        .depth_stencil = *draw.depth_stencil,
        .blend = *draw.blend,
        .vertex_input = *draw.vertex_input,
        .vertex_buffers = *draw.vertex_buffers,
        .topology = inputs.topology,
        .captures_outputs = draw.transform_feedback->enable != 0,
        .has_geometry_stage = inputs.has_geometry_stage,
    };
    m_pipeline_cache.SetGraphicsState(BuildFixedPipelineState(
        m_device.SupportsDepth24Stencil8(), blocks, CurrentPipelineAttachments()));
}

PipelineAttachments RasterizerMetal::CurrentPipelineAttachments() {
    PipelineAttachments attachments;
    attachments.depth_texture = m_render_pass.depth_stencil.texture;
    const auto set_attachments = [&](const Framebuffer& framebuffer) {
        const RenderPassState& pass = framebuffer.GetRenderPassState();
        attachments.formats = framebuffer.ColorFormats();
        attachments.num_color = pass.num_color;
        attachments.sample_count = pass.sample_count;
    };
    if (m_current_framebuffer) {
        set_attachments(*m_current_framebuffer);
    } else {
        std::scoped_lock lock{m_texture_cache.mutex};
        if (const Framebuffer* framebuffer = m_texture_cache.GetFramebuffer()) {
            set_attachments(*framebuffer);
        }
    }
    return attachments;
}

void RasterizerMetal::VerifyDrawContext(const DrawContext& draw) {
    const Maxwell3D::Regs& regs = maxwell3d->regs;
    const bool has_geometry_stage = m_pipeline_state_inputs.has_geometry_stage;
    VerifyPipelineState(m_pipeline_cache.GraphicsState(),
                        FromRegisters::PipelineState(m_device.SupportsDepth24Stencil8(), regs,
                                                     GuestTopology(ir_draw->command.args.topology),
                                                     has_geometry_stage,
                                                     CurrentPipelineAttachments()));
    VerifyDrawState(regs,
                    HostDrawState{
                        .raster = draw.raster,
                        .dynamic = m_recorded_dynamic,
                        .depth_stencil = draw.depth_stencil_state,
                        .viewports = m_viewports.Recorded(),
                    },
                    HostDrawInputs{
                        .topology = draw.topology,
                        .viewport_target = m_viewports.Target(),
                        .has_depth = m_render_pass.depth_stencil.texture != nullptr,
                        .has_stencil = m_render_pass.depth_stencil.has_stencil,
                        .needs_d24_offset = !m_device.SupportsDepth24Stencil8(),
                        .only_vertex_writes = draw.discard_with_vertex_writes,
                    });
}

} // namespace Metal
