// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yuzu_video_core/accelerate_dma.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/descriptor_lookup.h"
#include "yuzu_video_core/ir/compute_batch_tracker.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/metal_common/metal_memory_allocator.h"
#include "yuzu_video_core/pointer_windows.h"
#include "yuzu_video_core/rasterizer_core.h"
#include "yuzu_video_core/renderer_metal/mtl_argument_buffer.h"
#include "yuzu_video_core/renderer_metal/mtl_blit_image.h"
#include "yuzu_video_core/renderer_metal/mtl_buffer_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_draw_state.h"
#include "yuzu_video_core/renderer_metal/mtl_fence_manager.h"
#include "yuzu_video_core/renderer_metal/mtl_pipeline_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_query_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_render_pass_state.h"
#include "yuzu_video_core/renderer_metal/mtl_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_metal/mtl_texture_cache.h"
#include "yuzu_video_core/renderer_metal/mtl_transform_feedback.h"
#include "yuzu_video_core/shader_resources.h"

namespace Core {
class System;
}

namespace Metal {
class Device;
class Scheduler;

// Whether captured transform feedback is written back to guest RAM. Not dead
// code: Legends Z-A's character creator captures a mesh, fences and reads the
// vertices back on the CPU, so having this off is a known correctness
// compromise. Off anyway - the guest only sees the write if the drain waits for
// the capture first, and that wait costs 1758 flushes a second, GPU occupancy
// 88% -> 42%, Legends Z-A 21 -> 17 fps. Waiting on the capture's own tick
// instead of Finish()ing changes nothing, it is still in the unsubmitted chunk.
// Re-enable once captures can be published without a pipeline stall.
constexpr bool XFB_WRITEBACK_ENABLED = false;

class AccelerateDMA final
    : public VideoCommon::AccelerateDMACore<AccelerateDMA, BufferCache, TextureCache, Scheduler> {
public:
    using AccelerateDMACore::AccelerateDMACore;

    /// Copies are recorded outside of a pass, in the submission their resources were marked with
    class CopyScope {
    public:
        explicit CopyScope(Scheduler& scheduler_) : scheduler{scheduler_} {
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.DeferBoundaryFlush(true);
        }
        ~CopyScope() {
            scheduler.DeferBoundaryFlush(false);
        }
        CopyScope(const CopyScope&) = delete;
        CopyScope& operator=(const CopyScope&) = delete;

    private:
        Scheduler& scheduler;
    };
    static constexpr bool COPIES_IMAGES = false;

    [[nodiscard]] static bool AcceptsImageRows(const Image&, const VideoCommon::IR::ImageCopy&,
                                               const VideoCommon::IR::BufferOperand&,
                                               const VideoCommon::IR::ImageOperand&) {
        return true;
    }
    [[nodiscard]] static bool AcceptsImageCopy(const Image&, const VideoCommon::BufferImageCopy&,
                                               uint64_t) {
        return true;
    }
    static void MarkCopied(Buffer& buffer) {
        buffer.MarkGpuCopy();
    }
};

/// Metal rasterizer. A draw whose pipeline fails to build is skipped rather
/// than issued with wrong state.
class RasterizerMetal final : public VideoCommon::RasterizerCore<RasterizerMetal> {
public:
    explicit RasterizerMetal(Tegra::GPU& gpu, Tegra::MaxwellDeviceMemoryManager& device_memory,
                             const Device& device, MemoryAllocator& memory_allocator,
                             StagingBufferPool& staging_pool, Scheduler& scheduler);
    ~RasterizerMetal() override;

    void Draw(bool is_indexed, uint32_t instance_count) override;
    bool DrawIndirect() override;
    void DrawTexture(const VideoCommon::IR::DrawTextureCommand&) override;
    void Clear(const VideoCommon::IR::ClearCommand&) override;
    void DispatchCompute(const VideoCommon::IR::ComputeCommand& command) override;
    void ResetCounter(VideoCommon::QueryType type) override;
    void Query(const VideoCommon::IR::QueryCommand&) override;
    std::optional<uint32_t> PendingSemaphoreValue(GPUVAddr addr) override;
    bool HasPendingResult(DAddr addr, uint64_t size) override;
    void GpuWrittenResults(DAddr addr, uint64_t size,
                           std::vector<std::pair<DAddr, uint64_t>>& ranges) override;
    bool IsCachedOnlyForQueryResults(DAddr addr, uint64_t size) const;
    void SignalReference() override;
    void WaitForIdle() override;
    void FragmentBarrier() override;
    void TiledCacheBarrier() override;
    void FlushCommands() override;

    bool AccelerateConditionalRendering() override;
    bool TryFlushQueryResults(DAddr addr, uint64_t size) override;
    bool HasDrawTransformFeedback() override;

    /// Hands recorded work to the worker and commits mid-frame. Without this a
    /// guest thread waiting on a fence waits out the whole frame's command list.
    void FlushWork();

    /// Null when @p config has not been rendered yet. Optionally reports the
    /// view's UNSCALED guest extent, what a guest-space crop is normalised to.
    [[nodiscard]] MTL::Texture* GetFramebufferTexture(const Tegra::FramebufferConfig& config,
                                                      uint32_t* unscaled_width = nullptr,
                                                      uint32_t* unscaled_height = nullptr);

    void SetWaitingForScene(bool waiting) {
        m_pipeline_cache.SetWaitingForScene(waiting);
    }

private:
    /// Ends the open pass at a guest barrier, or leaves that to the next draws when they can tell.
    void EndPassAtBarrier();

    friend class VideoCommon::RasterizerCore<RasterizerMetal>;

    // What RasterizerCore asks
    // clang-format off
    [[nodiscard]] Tegra::GPU& Gpu() noexcept { return m_gpu; }
    [[nodiscard]] Tegra::MaxwellDeviceMemoryManager& DeviceMemory() const noexcept { return m_device_memory; }
    [[nodiscard]] VideoCommon::Coherence::Manager& CoherenceManager() noexcept { return m_coherence_manager; }
    [[nodiscard]] VideoCommon::Coherence::ManagerMode CoherenceMode() const noexcept { return m_coherence_mode; }
    [[nodiscard]] VideoCommon::ResourceLifetimeManager& Lifetime() noexcept { return m_lifetime_manager; }
    [[nodiscard]] Scheduler& GpuScheduler() noexcept { return m_scheduler; }
    [[nodiscard]] StagingBufferPool& Staging() noexcept { return m_staging_pool; }
    [[nodiscard]] TextureCache& Textures() noexcept { return m_texture_cache; }
    [[nodiscard]] const TextureCache& Textures() const noexcept { return m_texture_cache; }
    [[nodiscard]] BufferCache& Buffers() noexcept { return m_buffer_cache; }
    [[nodiscard]] const BufferCache& Buffers() const noexcept { return m_buffer_cache; }
    [[nodiscard]] PipelineCache& Pipelines() noexcept { return m_pipeline_cache; }
    [[nodiscard]] FenceManager& Fences() noexcept { return m_fence_manager; }
    [[nodiscard]] AccelerateDMA& DmaEngine() noexcept { return m_accelerate_dma; }
    // clang-format on
    static constexpr bool FLUSH_AREAS_INCLUDE_BUFFERS = true;

    void FlushQueryResults(DAddr addr, uint64_t size) {
        m_query_cache.FlushRegion(addr, size);
    }
    [[nodiscard]] bool HasUnwrittenQueryResults(DAddr addr, uint64_t size) {
        return m_query_cache.IsRegionGpuModified(addr, size);
    }
    void DropQueryResults(DAddr addr, uint64_t size) {
        m_query_cache.InvalidateRegion(addr, size);
    }
    void DropQueryResultsOnCpuWrite(DAddr addr, uint64_t size) {
        m_query_cache.InvalidateRegion(addr, size, /*deferred_payloads_only=*/true);
    }
    [[nodiscard]] bool ProtectsQueryResults(DAddr addr, uint64_t size) const {
        return m_query_cache.AwaitsProtectedResult(addr, size);
    }
    [[nodiscard]] bool HoldsQueryResultPage(DAddr page) const {
        return m_query_cache.HoldsResultPage(page);
    }

    void OnCpuWriteOutsideBuffers(DAddr, uint64_t) {}
    /// Captures the guest may read after the signal
    void PrepareGuestSignal() {
        DrainPendingXfb(XfbDrain::ForGuestRead);
    }
    void OnChannelCreated(Tegra::Control::ChannelState& channel) {
        m_query_cache.CreateChannel(channel);
    }
    void OnChannelBound(Tegra::Control::ChannelState& channel);
    void BeforeChannelReleased(int32_t channel_id);
    void OnFrameEnd();
    void AfterFrameEnd() {
        m_pipeline_cache.EndFrame();
    }

    static constexpr uint32_t NO_VISIBILITY_SLOT = QueryCacheRuntime::NO_VISIBILITY_SLOT;

    /// Distinct from m_draw_counter: resetting that one here would make
    /// FlushCommands drop a buffer that does have work in it.
    uint32_t m_flush_work_counter{};
    uint32_t m_dispatch_checks{};
    /// Work units per submission, halved whenever the GPU watchdog kills one.
    uint32_t m_work_to_commit{512};
    uint32_t m_seen_timeouts{};
    /// Wall-clock time and GPU tick of the last watchdog kill or bound growth.
    /// Growing back requires both real elapsed time without a kill and completed
    /// GPU submissions, so draw-heavy titles settle instead of bouncing back in
    /// milliseconds.
    std::chrono::steady_clock::time_point m_last_watchdog_event{};
    uint64_t m_watchdog_gpu_tick{};
    static constexpr std::chrono::seconds WATCHDOG_GROW_COOLDOWN{10};
    static constexpr uint64_t WATCHDOG_GROW_MIN_GPU_TICKS = 64;
    /// Encoded GPU work beyond the draws themselves (capture kernels, index
    /// expansions, gathers), so the cadence follows the command buffer.
    uint32_t m_recorded_gpu_work{};
    /// Submission the FlushWork counters belong to.
    uint64_t m_flush_work_tick{};

    /// Clearing more than the guest asked for destroys contents it expected to keep.
    struct ClearAspects {
        bool color{};
        bool depth{};
        bool stencil{};
        uint32_t color_target{};
        /// A clear is a load action, which would cover every layer of the pass.
        uint32_t layer{};
        uint32_t layer_count{1};
        /// A load action has no channel mask, so a partial clear must be drawn.
        uint32_t color_mask{0xf};
        /// The guest's stencil write mask, for the same reason.
        uint32_t stencil_mask{0xff};
        /// Non-null when the clear is predicated on the GPU via conditional indirect args.
        MTL::Buffer* indirect_buffer{};
        uint32_t indirect_offset{};
    };

    struct IndirectDraw {
        MTL::Buffer* buffer{};
        uint32_t offset{};
        uint32_t stride{};
        /// Entry count resolved on the GPU. See IndexPass::PatchIndirectCount.
        bool include_count{};
        /// The "indirect buffer" is a transform-feedback BYTE count, not draw
        /// arguments. See IndexPass::MakeByteCountDrawArgs.
        bool is_byte_count{};
        uint32_t count{};
        uint32_t instance_mask{0xFFFFFFFFu};
    };

    /// @p indirect is null for an ordinary draw.
    void DrawImpl(bool is_indexed, uint32_t instance_count, const IndirectDraw* indirect);

    /// False when there is nothing to draw into.
    bool UpdateRenderTargets(bool is_clear, const ClearAspects& aspects,
                             const VideoCommon::IR::ClearCommand* clear = nullptr);
    /// Points aliased colour slots that `written` leaves alone at throwaway
    /// memoryless targets, so only the slot that writes stores to the image.
    void ScratchUnwrittenAliases(RenderPassState& pass, uint32_t written);

    void UpdatePipelineState();
    [[nodiscard]] PipelineAttachments CurrentPipelineAttachments();

    /// Sets the dirty flags of what changed in the blocks since the last call
    void TakeBlockChanges();

    /// What UpdatePipelineState reads besides the state its dirty flag covers.
    struct PipelineStateInputs {
        const void* engine{};
        const void* framebuffer{};
        uint64_t rt_dirty_generation{}; ///< a new framebuffer can take the address of a freed one
        VideoCommon::IR::Topology topology{};
        bool has_geometry_stage{};

        [[nodiscard]] bool operator==(const PipelineStateInputs&) const noexcept = default;
    };

    struct StageResources {
        StagingBufferRef argument_buffer{};
        StagingBufferRef table_argument_buffer{};
        /// The draw must be dropped: the encoder still holds the previous
        /// draw's buffer, so rendering anyway samples another object's data.
        bool resources_failed{};
        /// Fragment stage: the shader reads color attachments through framebuffer
        /// fetch and wants its push constant block, with this selector, bound.
        bool reads_attachments{};
        uint32_t attachment_reads{~0U};
        /// Resolution scaling push constants (matches RescalingLayout word layout:
        /// 4 texture mask words + 2 image mask words).
        bool uses_rescaling{};
        std::array<uint32_t, 6> rescaling_masks{};
        /// Vertex stage: true when at least one bound texture/image was written by
        /// the GPU (so a StageFragment -> StageVertex barrier is needed).
        bool reads_gpu_texture{};
        /// Emulated geometry stages: the stage takes nothing that the submission being recorded
        /// writes, so it can run ahead of it and leave the render pass open.
        bool can_run_ahead{};
    };

    /// Picks the color attachment each pixel local read of the fragment shader takes
    /// through framebuffer fetch, and nulls the view it would have sampled instead.
    uint32_t SelectAttachmentReads(const CompactStageInfo& fragment,
                              std::span<const VideoCommon::Bindings::AttachmentRead> reads,
                              std::span<VideoCommon::ImageViewInOut> views, uint32_t scratch);

    /// The colour attachments a draw with `pipeline` may modify.
    [[nodiscard]] uint32_t WrittenColorAttachments(const GraphicsPipeline& pipeline) const;

    /// The aliased colour slots a draw writing `written` renders into scratch.
    [[nodiscard]] uint32_t AliasScratch(uint32_t num_color, uint32_t written) const;

    struct VtgStageBindings {
        bool is_indexed{};
        bool is_indirect{};
        uint32_t indirect_instance_mask{0xFFFFFFFFu};
        uint32_t vertex_count{};
        uint32_t instance_count{};
        uint32_t base_vertex{};
        uint32_t first_index{};
        uint32_t base_instance{};
        uint32_t index_bytes{};

        bool runs{};
        uint32_t vertex_invocations{};
        uint32_t geometry_invocations{};
        uint32_t output_vertices{};
        uint32_t output_indices{};
        uint32_t total_primitives{};
        uint32_t indirect_capacity{};
        StagingBufferRef info_buffer;
        StagingBufferRef vertex_out;
        StagingBufferRef geometry_out;
        StagingBufferRef index_out;
        /// A vertex or index buffer is written by the submission being recorded
        bool reads_submission_writes{};
        MTL::Buffer* indirect_args_buffer{};
        uint32_t indirect_args_offset{};
        uint64_t index_size{};
        bool emits_points{};
        StagingBufferRef passthrough_arg_buffer;
    };

    struct VtgDispatch {
        StagingBufferRef vertex_arg_buffer;
        MTL::Buffer* index_buffer{};
        uint64_t index_gpu_address{};
        uint32_t index_offset{};
        uint32_t index_count{};
        MTL::Buffer* indirect_draw_buffer{};
        uint32_t indirect_draw_offset{};
    };

    /// Addresses the kernels of an emulated geometry stage take after the guest's buffers
    struct VtgArguments {
        boost::container::small_vector<uint64_t, 3 + Shader::VtgDrawInfo::NUM_ATTRIBUTES> vertex;
        std::array<uint64_t, 4> geometry{};
    };

    /// Push constants of the graphics stages
    struct DrawPushConstants {
        uint32_t attachment_reads{};
        uint32_t down_factor_bits{0x3F800000u};
        std::array<float, 4> render_area{};
        std::array<uint32_t, 6> rescaling_masks{};
        bool has_pointer_windows{}; ///< the windows themselves are large, and rare

        [[nodiscard]] bool operator==(const DrawPushConstants&) const noexcept = default;
    };

    /// A draw on its way through the stages of DrawImpl, in the order they fill it
    struct DrawContext {
        bool is_indexed{}; ///< as the guest draws it
        uint32_t instance_count{};
        const IndirectDraw* guest_indirect{}; ///< null for an ordinary draw

        // SelectDrawPipeline
        GraphicsPipeline* pipeline{};
        /// Non-null when the guest's geometry stage is emulated: the vertex program
        /// runs as a compute kernel, a second expands its output into primitives, and
        /// the render pipeline's vertex function is a generated passthrough.
        const GeometryEmulation* geometry{};
        const VtgEmulation* vtg{};
        const GeometryEmulation* xfb_capture{}; ///< only captures, the draw is an ordinary one
        bool vtg_xfb{};
        bool vtg_gpu_indirect{};
        bool discard_with_vertex_writes{}; ///< rasterizes nothing, but its vertex stage writes

        // TestDrawPredicate
        bool use_gpu_predicate{};

        // BindDrawResources, then ResolveDrawIndices and ResolveVertexStreams
        DrawParams params{}; ///< as Metal draws it
        VtgStageBindings vtg_bindings{};
        std::array<StageResources, NUM_PIPELINE_STAGES> stages{};
        IndexBufferBinding index_binding{};
        std::span<const BufferBinding> vertex_bindings{};
        uint32_t enabled_vertex_slots{};
        uint32_t vertex_stream_mask{};
        boost::container::small_vector<uint64_t, 4> vertex_stream_addrs;

        // ResolveDrawState
        VideoCommon::IR::Topology topology{}; ///< what the rasterizer gets
        MTL::PrimitiveType primitive{MTL::PrimitiveTypeTriangle};
        RasterState raster{};
        DepthStencilState depth_stencil_state{}; ///< as the guest set it
        MTL::DepthStencilState* depth_stencil{};
        MTL::Texture* d24_equal_depth_tex{}; ///< the shader does the depth test against it

        // RecordDrawCaptures, then ResolveIndirectDraw and ResolveDrawPredicate
        VtgDispatch vtg_dispatch{};
        IndirectDraw indirect{}; ///< no buffer when the CPU knows the arguments

        // OpenDrawPass
        uint32_t written_attachments{};
        uint32_t visibility_slot{};

        // What the worker does not have yet
        bool viewports_changed{};
        bool dynamic_changed{};
        bool push_changed{};
        bool vertex_push{}; ///< does the stage read the push constants
        bool fragment_push{};
    };

    /// Writes one argument buffer PER STAGE - never one shared: SPIRV-Cross
    /// numbers `[[id(N)]]` from zero independently for each stage.
    void ConfigureGraphicsResources(GraphicsPipeline& pipeline, bool is_indexed,
                                    std::array<StageResources, NUM_PIPELINE_STAGES>& out,
                                    bool descriptors_synced = false,
                                    VtgStageBindings* vtg_bindings = nullptr,
                                    GraphicsPipeline** out_pipeline = nullptr);

    enum class PredicateDecision {
        Draw,
        Skip,
        TestOnGpu, ///< MakePredicatedDraw gives the arguments that draw or skip
    };

    /// Conditional rendering, for a draw or a clear
    [[nodiscard]] PredicateDecision DecidePredicate(bool can_test_on_gpu);
    /// Waits for the values if the GPU still counts them
    [[nodiscard]] bool EvaluatePredicateOnCpu();

    // The stages of DrawImpl, in order. Those that return a bool drop the draw when it is false.

    /// Resolves the render targets and the pipeline state
    [[nodiscard]] bool PrepareDrawTargets();
    [[nodiscard]] bool SelectDrawPipeline(DrawContext& draw);
    /// Conditional rendering: false when the CPU already knows the draw is off
    [[nodiscard]] bool TestDrawPredicate(DrawContext& draw);
    /// Returns the submission the bindings are made for
    [[nodiscard]] uint64_t BeginDrawBindings(const DrawContext& draw);
    [[nodiscard]] bool BindDrawResources(DrawContext& draw);
    [[nodiscard]] bool ResolveDrawIndices(DrawContext& draw);
    void ResolveVertexStreams(DrawContext& draw);
    /// Raster, depth and stencil state
    void ResolveDrawState(DrawContext& draw);
    /// Transform feedback, and the geometry stage when it is emulated
    [[nodiscard]] bool RecordDrawCaptures(DrawContext& draw);
    [[nodiscard]] bool ResolveIndirectDraw(DrawContext& draw);
    /// Lets the GPU test the condition
    [[nodiscard]] bool ResolveDrawPredicate(DrawContext& draw);
    [[nodiscard]] bool UpdateDrawViewports(DrawContext& draw);
    void OpenDrawPass(DrawContext& draw);
    void UpdateDynamicState(DrawContext& draw);
    void UpdatePushConstants(DrawContext& draw);
    /// NXEMU_GPU_IR=verify: compares the state of the draw with the registers
    void VerifyDrawContext(const DrawContext& draw);
    void RecordDraw(DrawContext& draw);
    void FinishDraw(const DrawContext& draw, uint64_t bind_tick);

    /// Sizes the scratch buffers of an emulated geometry stage and fills its draw info
    [[nodiscard]] bool PrepareVtgDispatch(const VtgEmulation& vtg, VtgStageBindings& bindings,
                                          VtgArguments& arguments);
    /// Copies what an emulated geometry stage emits into the guest's feedback buffers
    void GatherVtgXfb(const VtgEmulation& vtg, const VtgStageBindings& bindings);
    [[nodiscard]] bool RecordVtgDispatch(
        GraphicsPipeline& pipeline, const VtgEmulation& vtg, const VtgStageBindings& bindings,
        const std::array<StageResources, NUM_PIPELINE_STAGES>& stages, VtgDispatch& out);

    struct RuntimeImageWriteState {
        StagingBufferRef mask{};
        uint32_t mask_words{};
        bool has_candidates{};
        std::vector<VideoCommon::ImageViewId> views;
    };

    using MetalComputeBatchTracker =
        VideoCommon::IR::ComputeBatchTracker<const MTL::Buffer*, const void*>;

    // Metal tracks the hazards of its textures: dispatches only name the images they use
    using ComputeDispatchAccesses =
        VideoCommon::IR::ComputeDispatchAccesses<const MTL::Buffer*, const void*>;

    /// Binds the texel buffers of a stage, or of the compute shader, in the buffer cache. The
    /// texture cache resolved their views only to find their addresses and sizes.
    void BindTexelBuffers(std::optional<size_t> stage,
                          std::span<const Shader::TextureBufferDescriptor> texture_buffers,
                          std::span<const Shader::ImageBufferDescriptor> image_buffers,
                          std::span<const VideoCommon::ImageViewInOut> views, size_t& view_it);
    [[nodiscard]] uint64_t BuildStorageBufferSizes();
    void AddTexelBufferArguments(std::span<const Shader::TextureBufferDescriptor> texture_buffers,
                                 std::span<const Shader::ImageBufferDescriptor> image_buffers,
                                 size_t& view_it);
    /// @param rescaling Null when the shader does not need it
    /// @param reads_gpu_texture Set when the GPU wrote one of the images; may be null
    void AddImageArguments(std::span<const Shader::ImageDescriptor> images,
                           std::span<const VideoCommon::ImageViewInOut> views, size_t& view_it,
                           const ImageView& null_view,
                           VideoCommon::Bindings::RescalingMasks* rescaling,
                           bool* reads_gpu_texture);

    [[nodiscard]] bool ConfigureComputeResources(
        const VideoCommon::IR::ComputeCommand& qmd, ComputePipeline& pipeline,
        StagingBufferRef& out_argument_buffer, StagingBufferRef& out_table_argument_buffer,
        std::array<uint32_t, 6>& out_rescaling_masks,
        std::array<uint32_t, BufferCache::MAX_WRITE_TRACK_SLOTS * 2>& out_write_tracking,
        uint32_t& out_write_tracking_bytes, RuntimeImageWriteState& out_runtime_image_writes,
        ComputeDispatchAccesses& out_accesses, ComputePipeline** out_pipeline = nullptr);

    Tegra::GPU& m_gpu;
    Tegra::MaxwellDeviceMemoryManager& m_device_memory;
    const Device& m_device;
    MemoryAllocator& m_memory_allocator;
    Scheduler& m_scheduler;
    VideoCommon::ResourceLifetimeManager m_lifetime_manager;
    VideoCommon::Coherence::ManagerMode m_coherence_mode =
        VideoCommon::Coherence::Manager::DefaultMode();
    VideoCommon::Coherence::Manager m_coherence_manager{
        m_coherence_mode == VideoCommon::Coherence::ManagerMode::Verify};
    StagingBufferPool& m_staging_pool;

    /// Declared before the caches, which hold a reference to it.
    BlitImageHelper m_blit_image;

    TextureCacheRuntime m_texture_cache_runtime;
    TextureCache m_texture_cache;

    BufferCacheRuntime m_buffer_cache_runtime;
    BufferCache m_buffer_cache;

    PipelineCache m_pipeline_cache;
    /// Gathers the captured varyings into the guest's feedback buffers. The
    /// draw still renders after.
    bool RecordXfbCapture(GraphicsPipeline& pipeline, const GeometryEmulation& xfb,
                          VideoCommon::IR::Topology topology,
                          bool is_indexed, uint32_t count, uint32_t first_index, uint32_t base_vertex,
                          uint32_t num_instances,
                          const std::array<StageResources, NUM_PIPELINE_STAGES>& stages,
                          std::span<const BufferBinding> vertex_bindings, uint32_t enabled_vertex_slots);

    ArgumentBufferBuilder m_argument_buffer;
    TransformFeedback m_transform_feedback;

    /// Cumulative like the hardware counters, per stream since the guest asks
    /// each of the four separately (subreport picks it).
    std::array<uint64_t, 4> m_xfb_primitives{};
    /// Base vertex and base instance of the draw being recorded.
    std::array<uint32_t, 2> m_capture_draw_base{};
    std::array<uint64_t, 4> m_xfb_bytes{};
    bool m_xfb_session_active{};
    uint32_t m_xfb_session{}; ///< FeedbackState::session of the last draw
    std::array<uint64_t, 4> m_xfb_session_addr{};
    Owned<MTL::Buffer> m_xfb_counter_buffer;
    std::array<bool, 4> m_xfb_vtg_pending{};
    std::array<uint64_t, 4> m_xfb_vtg_tick{};
    std::array<bool, 4> m_xfb_gpu_counter_synced{true, true, true, true};

    void EnsureXfbCounterBuffer();
    void ResetXfbGpuCounters(uint32_t stream_mask, bool reset_bytes, bool reset_primitives);
    void SyncCpuXfbCountersToGpu(uint32_t stream_mask);
    void BeginOrSyncXfbSession();
    void ResolvePendingVtgXfbCounters(uint32_t stream);

    /// One captured varying to move to guest memory, in bytes.
    struct XfbCopy {
        uint32_t src_offset;
        uint32_t dst_offset;
        uint32_t components;
    };
    /// A capture recorded this frame, also written to guest RAM at TickFrame.
    struct PendingXfbGather {
        /// Borrowed from TransformFeedback's segment pool, not owned, so a
        /// capture never pins a fresh allocation in the residency set.
        MTL::Buffer* capture{};
        uint64_t tick{};
        uint32_t capture_stride;
        uint32_t vertices;
        struct Destination {
            uint64_t guest_address;
            /// Bytes the guest made available at guest_address. The write-back
            /// is clamped to it, an overrun lands in the next mesh.
            uint64_t guest_size;
            uint32_t out_stride;
            boost::container::small_vector<XfbCopy, 16> copies;
        };
        boost::container::small_vector<Destination, 4> destinations;
    };
    std::vector<PendingXfbGather> m_pending_xfb;

    enum class XfbDrain {
        /// Retire what the GPU has already finished. Never blocks.
        WhenComplete,
        /// Wait, then scatter into guest RAM. For anything that makes a capture
        /// visible to the guest.
        ForGuestRead,
        /// As ForGuestRead, at frame end. TickFrame relies on the wait to throttle.
        Throttle,
    };

    /// The guest-RAM gather this exists for is off (see XFB_WRITEBACK_ENABLED), so
    /// fences, queries and sync points no longer wait; that cost ~170 pipeline
    /// drains a frame.
    void DrainPendingXfb(XfbDrain drain);

    QueryCacheRuntime m_query_cache_runtime;
    QueryCache m_query_cache;
    FenceManager m_fence_manager;

    /// So FlushCommands() can avoid committing an empty command buffer.
    uint32_t m_draw_counter{};
    /// True once any draw in the current frame wrote storage from the vertex stage (e.g. skinning).
    bool m_frame_had_vertex_storage_writes{};
    /// Submission tick of the last recorded draw/clear/dispatch. If a fence already
    /// flushed this tick, FlushCommands() skips a redundant empty submission.
    uint64_t m_last_draw_tick{};

    /// Opened just before the draw, so uploads can't close the encoder first.
    RenderPassState m_render_pass{};
    bool m_has_render_pass{};
    /// Framebuffer::ColorAliasMask of the pass in m_render_pass.
    uint32_t m_color_alias_mask{};
    std::array<uint32_t, 8> m_color_alias_groups{};
    PipelineStateInputs m_pipeline_state_inputs{};
    const Framebuffer* m_current_framebuffer{};
    uint64_t m_rt_dirty_generation{};

    /// Slots ScratchUnwrittenAliases sent to scratch last, kept for draws that
    /// write none of a group so they do not split the pass.
    uint32_t m_alias_scratch{};
    /// What was last recorded for the worker, which only gets the changes
    ViewportCache m_viewports;
    DynamicState m_recorded_dynamic{};
    DrawPushConstants m_recorded_push{};
    Shader::Backend::SPIRV::PointerWindowWords m_recorded_pointer_windows{};
    bool m_dynamic_recorded{};
    bool m_push_recorded{};
    /// Windows over global memory the current draw's shaders reach through loaded pointers,
    /// filled by ConfigureGraphicsResources
    VideoCommon::PointerWindowBuilder m_pointer_window_builder;
    VideoCommon::PointerWindows m_pointer_windows{};
    /// The engine the viewports were made for
    const void* m_viewports_engine{};
    /// Render pass serial & attachment write mask already reported to TextureCache.
    uint64_t m_pass_marked_rt_serial{~0ull};
    uint32_t m_pass_marked_rt_mask{};
    const Framebuffer* m_alias_framebuffer{};

    AccelerateDMA m_accelerate_dma;
    /// Submission whose draws had their vertex buffer usage marked.
    uint64_t m_vertex_usage_tick{};
    /// Reused per-draw descriptor scratch vectors and sampler memoizer (matches Vulkan's
    /// GraphicsPipeline::sampler_lookup) so large bindless arrays (e.g. RE Engine 929-2644
    /// textures/stage) avoid repeated heap reallocations and redundant guest-memory TSC lookups.
    std::vector<VideoCommon::ImageViewInOut> m_scratch_views;
    std::vector<VideoCommon::SamplerId> m_scratch_samplers;
    VideoCommon::DrawDescriptorCache<VideoCommon::SamplerId, 256> m_sampler_cache;
    /// Per-tick cache for Set 1 bindless texture/sampler tables so draws sharing
    /// the same guest TIC/TSC table skip rebuilding and re-hashing thousands of
    /// entries on every draw.
    struct DirectTableBinding {
        uint32_t count;
        Shader::TextureType type;
        bool is_multisample;

        bool operator==(const DirectTableBinding&) const = default;
    };
    struct DirectTable {
        StagingBufferRef buffer{};
        uint32_t slot_count{};
        std::bitset<128> rescaled{};
    };
    struct DirectTableCacheEntry {
        boost::container::small_vector<DirectTableBinding, 4> bindings;
        uint64_t tick{};
        uint64_t view_generation{};
        uint64_t table_version{};
        uint32_t runtime_sampler_count{};
        bool is_rescaling{};
        bool is_compute{};
        DirectTable table{};
    };
    DirectTable BuildDirectTextureTable(const CompactStageInfo& info,
                                        const VideoCommon::RuntimeTextureTable& table,
                                        bool track_rescaling, bool is_compute);
    std::array<DirectTableCacheEntry, 8> m_direct_table_cache{};
    uint32_t m_direct_table_cache_next{};
    uint64_t m_direct_table_rt_generation{};
    /// Per-tick cbuf-level cache for large Set 0 combined texture+sampler arrays
    /// (e.g. RE Engine's 256-928 element probe/decal arrays). Matching raw cbuf bytes
    /// lets Phase 1 push only the deduplicated unique TIC/TSC handles through
    /// FillGraphicsImageViews + CheckFeedbackLoop + GetGraphicsSamplerId, skipping
    /// >95% of redundant handle reads and view lookups while staying 100% exact on
    /// silent TIC/TSC mutations, CpuModified uploads, and feedback loops.
    struct LargeSet0ArrayCacheEntry {
        uint64_t tick{};
        uint64_t view_generation{};
        GPUVAddr cbuf_addr{};
        uint32_t cbuf_offset{};
        uint32_t stride{};
        uint32_t count{};
        uint32_t shift_left{};
        uint32_t mask{};
        uint32_t handle_or_const{};
        Shader::TextureType type{};
        bool is_multisample{};
        bool dimensions_only{};
        bool via_header_index{};
        bool is_rescaling{};
        bool desc_rescaled{};
        uint64_t slots_hash{};
        std::vector<uint32_t> raw_handles;
        std::vector<uint32_t> unique_tic_indices;
        std::vector<uint32_t> unique_tsc_indices;
        std::vector<uint16_t> elem_to_unique_tic;
        std::vector<uint16_t> elem_to_unique_tsc;
        std::vector<VideoCommon::ImageViewId> unique_view_ids;
        std::vector<VideoCommon::SamplerId> unique_sampler_ids;
        std::vector<uint64_t> slots;
    };
    std::array<LargeSet0ArrayCacheEntry, 16> m_large_set0_cache{};
    uint32_t m_large_set0_cache_next{};

    /// Submits queued readback copies promptly when leaving a CPU-read render target.
    void CommitPendingReadbacks();
    MetalComputeBatchTracker m_compute_batch;
    uint64_t m_last_compute_record_epoch{~0ull};
    uint64_t m_last_compute_tick{~0ull};
};

} // namespace Metal
