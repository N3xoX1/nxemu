// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <queue>
#include <vector>

#include "yuzu_common/alignment.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/polyfill_thread.h"
#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCommon {
template <typename Trait>
class QueryCacheBase;
}

namespace Vulkan {

class CommandPool;
class Device;
class Framebuffer;
class GpuTimer;
class GraphicsPipeline;
class StateTracker;

struct QueryCacheParams;

/// The scheduler abstracts command buffer and fence management with an interface that's able to do
/// OpenGL-like operations on Vulkan command buffers.
class Scheduler {
public:
    explicit Scheduler(const Device& device, StateTracker& state_tracker);
    ~Scheduler();

    /// Sends the current execution context to the GPU.
    u64 Flush(VkSemaphore signal_semaphore = nullptr, VkSemaphore wait_semaphore = nullptr,
              std::optional<std::chrono::nanoseconds> frame_budget = std::nullopt);

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish(VkSemaphore signal_semaphore = nullptr, VkSemaphore wait_semaphore = nullptr);

    /// Waits for the worker thread to finish executing everything. After this function returns it's
    /// safe to touch worker resources.
    void WaitWorker();

    /// Sends the current chunk to the worker. Without `urgent`, a sleeping worker is woken
    /// only once a few chunks wait: the chunks are recorded before any submission anyway.
    void DispatchWork(bool urgent = true);

    /// Requests to begin a renderpass.
    void RequestRenderpass(const Framebuffer* framebuffer, u32 color_scratch_mask = 0);

    /// Requests a render pass that clears whole attachments as it begins, which spares tiled GPUs
    /// the load of their contents. clear_bits are the RenderPassKey::clear_mask bits of `slot`,
    /// Framebuffer's NUM_RT for depth. Returns false when the caller has to record the clear.
    [[nodiscard]] bool RequestClearingRenderpass(const Framebuffer* framebuffer, u32 clear_bits,
                                                 size_t slot, const VkClearValue& value);

    /// Requests the current execution context to be able to execute operations only allowed outside
    /// of a renderpass. When a render pass is ended, `extra_src_stages` is folded into its
    /// post-pass barrier; returns true when a render pass was ended.
    bool RequestOutsideRenderPassOperationContext(VkPipelineStageFlags extra_src_stages = 0);

    [[nodiscard]] bool IsInsideRenderPass() const noexcept {
        return state.renderpass != VK_NULL_HANDLE;
    }

    /// Pixels the current render pass stores and loads again if it is split.
    [[nodiscard]] u64 RenderPassSplitCost() const noexcept {
        return u64{state.render_area.width} * state.render_area.height *
               std::max<u32>(num_renderpass_images, 1);
    }

    /// Update the pipeline to the current execution context.
    bool UpdateGraphicsPipeline(GraphicsPipeline* pipeline);

    [[nodiscard]] bool IsGraphicsPipelineBound(const GraphicsPipeline* pipeline) const noexcept {
        return state.graphics_pipeline == pipeline;
    }

    /// Graphics draws report whether they use the bindless global set at set 0. True when a
    /// bindless draw must bind it: a draw of another layout or new command buffer state replaced it.
    bool UpdateBindlessSet(bool bindless) noexcept {
        const bool bind = bindless && !state.bindless_set_bound;
        state.bindless_set_bound = bindless;
        return bind;
    }

    /// Update the rescaling state. Returns true if the state has to be updated.
    bool UpdateRescaling(bool is_rescaling);

    /// Returns true when the graphics push constants differ from what is already recorded for
    /// this layout in the current render pass.
    bool UpdateGraphicsPushConstants(VkPipelineLayout layout, const void* data, u32 size);

    /// Clears cached graphics push constants so the next draw records them unconditionally.
    void InvalidateGraphicsPushConstants() noexcept {
        state.push_constants_layout = nullptr;
        state.push_constants_size = 0;
    }

    /// Invalidates current command buffer state except for render passes
    void InvalidateState();

    /// Notes that commands recorded on the current execution context write to a buffer.
    void MarkBufferWrite(VkBuffer buffer);

    /// Returns true when the current execution context writes to a buffer. Commands recorded on
    /// the upload buffer run before these writes and would read the previous contents.
    [[nodiscard]] bool IsBufferWritten(VkBuffer buffer) const noexcept;

    void MarkTransformFeedbackCountersWritten() noexcept {
        transform_feedback_counters_written = true;
    }

    /// Assigns the query cache.
    void SetQueryCache(VideoCommon::QueryCacheBase<QueryCacheParams>& query_cache_) {
        query_cache = &query_cache_;
    }

    // Registers a callback to perform on queue submission.
    void RegisterOnSubmit(std::function<void()>&& func) {
        on_submit = std::move(func);
    }

    /// Send work to a separate thread.
    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer, vk::CommandBuffer>
    void RecordWithUploadBuffer(T&& command) {
        RecordCommand(command, true);
    }

    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer>
    void Record(T&& c) {
        auto command = [command = std::move(c)](vk::CommandBuffer cmdbuf, vk::CommandBuffer) {
            command(cmdbuf);
        };
        RecordCommand(command, false);
    }

    /// While unchanged, the bindings of the last recorded draw are still bound
    [[nodiscard]] u64 RecordEpoch() const noexcept {
        return record_epoch;
    }

    /// Returns a value that changes each time attachment writes are made visible to later reads,
    /// by the end of a render pass or by a color feedback barrier.
    [[nodiscard]] u64 RenderPassEndTick() const noexcept {
        return render_pass_end_tick;
    }

    /// Records the index buffer binding of a draw. Returns false when the command buffer already
    /// has it bound: nothing has to be recorded.
    [[nodiscard]] bool UpdateIndexBinding(VkBuffer buffer, VkDeviceSize offset,
                                          VkIndexType type) noexcept {
        if (state.index_buffer == buffer && state.index_offset == offset &&
            state.index_type == type) {
            return false;
        }
        state.index_buffer = buffer;
        state.index_offset = offset;
        state.index_type = type;
        return true;
    }

    /// An index buffer is bound without UpdateIndexBinding
    void InvalidateIndexBinding() noexcept {
        state.index_buffer = VK_NULL_HANDLE;
    }

    /// A vertex buffer is bound without UpdateVertexBindings
    void InvalidateVertexBindings() noexcept {
        state.vertex_buffers_valid_mask = 0;
    }

    /// Deduplicates vertex buffer binds within the current command buffer.
    /// Returns false when every slot in [first, first + count) already matches.
    [[nodiscard]] bool UpdateVertexBindings(u32 first, u32 count, const VkBuffer* buffers,
                                            const VkDeviceSize* offsets, const VkDeviceSize* sizes,
                                            const VkDeviceSize* strides, bool eds) noexcept {
        if (first + count > state.vertex_buffers.size()) {
            state.vertex_buffers_valid_mask = 0;
            return true;
        }
        bool changed = false;
        for (u32 i = 0; i < count; ++i) {
            const u32 slot = first + i;
            const u32 bit = 1U << slot;
            if ((state.vertex_buffers_valid_mask & bit) != 0 &&
                state.vertex_buffers[slot] == buffers[i] &&
                state.vertex_offsets[slot] == offsets[i] &&
                (!eds || (state.vertex_sizes[slot] == sizes[i] &&
                          state.vertex_strides[slot] == strides[i]))) {
                continue;
            }
            state.vertex_buffers[slot] = buffers[i];
            state.vertex_offsets[slot] = offsets[i];
            if (eds) {
                state.vertex_sizes[slot] = sizes[i];
                state.vertex_strides[slot] = strides[i];
            }
            state.vertex_buffers_valid_mask |= bit;
            changed = true;
        }
        return changed;
    }

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return master_semaphore->CurrentTick();
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return master_semaphore->IsFree(tick);
    }

    /// Waits for the given tick to trigger on the GPU.
    void Wait(u64 tick) {
        if (tick >= master_semaphore->CurrentTick()) {
            // Make sure we are not waiting for the current tick without signalling
            Flush();
        }
        master_semaphore->Wait(tick);
    }

    /// Returns the master timeline semaphore.
    [[nodiscard]] MasterSemaphore& GetMasterSemaphore() const noexcept {
        return *master_semaphore;
    }

    /// Publishes compute accesses before later dispatches, draws and transfers on the GPU.
    static void ComputeMemoryBarrier(vk::CommandBuffer cmdbuf);

private:
    /// Records a command; uses_upload opens the upload command buffer before its chunk runs.
    template <typename T>
    void RecordCommand(T& command, bool uses_upload) {
        if (pass_begin_pending) {
            BeginPendingPass();
        }
        ++record_epoch;
        if (!chunk->Record(command)) {
            DispatchWork();
            (void)chunk->Record(command);
        }
        if (uses_upload) {
            chunk->MarkUpload();
        }
    }

    class Command {
    public:
        virtual ~Command() = default;

        virtual void Execute(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) const = 0;

        Command* GetNext() const {
            return next;
        }

        void SetNext(Command* next_) {
            next = next_;
        }

    private:
        Command* next = nullptr;
    };

    template <typename T>
    class TypedCommand final : public Command {
    public:
        explicit TypedCommand(T&& command_) : command{std::move(command_)} {}
        ~TypedCommand() override = default;

        TypedCommand(TypedCommand&&) = delete;
        TypedCommand& operator=(TypedCommand&&) = delete;

        void Execute(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) const override {
            command(cmdbuf, upload_cmdbuf);
        }

    private:
        T command;
    };

    class CommandChunk final {
    public:
        void ExecuteAll(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf);

        template <typename T>
        bool Record(T& command) {
            using FuncType = TypedCommand<T>;
            static_assert(sizeof(FuncType) < sizeof(data), "Lambda is too large");

            command_offset = Common::AlignUp(command_offset, alignof(FuncType));
            if (command_offset > sizeof(data) - sizeof(FuncType)) {
                return false;
            }
            Command* const current_last = last;
            last = new (data.data() + command_offset) FuncType(std::move(command));

            if (current_last) {
                current_last->SetNext(last);
            } else {
                first = last;
            }
            command_offset += sizeof(FuncType);
            return true;
        }

        void MarkSubmit() {
            submit = true;
        }

        void MarkUpload() {
            uses_upload = true;
        }

        bool UsesUpload() const {
            return uses_upload;
        }

        bool Empty() const {
            return command_offset == 0;
        }

        bool HasSubmit() const {
            return submit;
        }

        std::optional<std::chrono::nanoseconds> frame_budget;

    private:
        Command* first = nullptr;
        Command* last = nullptr;

        size_t command_offset = 0;
        bool submit = false;
        bool uses_upload = false;
        alignas(std::max_align_t) std::array<u8, 0x8000> data{};
    };

    struct State {
        VkRenderPass renderpass = nullptr;
        VkFramebuffer framebuffer = nullptr;
        VkExtent2D render_area = {0, 0};
        GraphicsPipeline* graphics_pipeline = nullptr;
        /// The bindless global set is bound at set 0 of the graphics bind point
        bool bindless_set_bound = false;
        VkPipelineLayout push_constants_layout = nullptr;
        std::array<u8, 64> push_constants_data{};
        u32 push_constants_size = 0;
        bool is_rescaling = false;
        bool rescaling_defined = false;
        VkBuffer index_buffer = VK_NULL_HANDLE;
        VkDeviceSize index_offset = 0;
        VkIndexType index_type = VK_INDEX_TYPE_UINT16;
        u32 vertex_buffers_valid_mask = 0;
        std::array<VkBuffer, 32> vertex_buffers{};
        std::array<VkDeviceSize, 32> vertex_offsets{};
        std::array<VkDeviceSize, 32> vertex_sizes{};
        std::array<VkDeviceSize, 32> vertex_strides{};
    };

    void WorkerThread(std::stop_token stop_token);
    /// Worker: waits until a chunk is queued or the worker stops
    void WaitForChunks(std::stop_token stop_token, u32& quick_idles);

    void AllocateWorkerCommandBuffer();
    /// Worker: begins the upload command buffer the first time a submission needs it
    void OpenWorkerUploadBuffer();

    u64 SubmitExecution(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                        std::optional<std::chrono::nanoseconds> frame_budget = std::nullopt);

    void AllocateNewContext();

    void EndPendingOperations();

    bool EndRenderPass(VkPipelineStageFlags extra_src_stages = 0);

    /// Records the begin of the requested render pass, with the clears gathered so far.
    void BeginPendingPass();

    void AcquireNewChunk();

    const Device& device;
    StateTracker& state_tracker;

    std::unique_ptr<MasterSemaphore> master_semaphore;
    std::unique_ptr<CommandPool> command_pool;
    std::unique_ptr<GpuTimer> gpu_timer;

    VideoCommon::QueryCacheBase<QueryCacheParams>* query_cache = nullptr;

    vk::CommandBuffer current_cmdbuf;
    vk::CommandBuffer current_upload_cmdbuf;
    /// Worker: true once current_upload_cmdbuf has begun for the current submission
    bool upload_cmdbuf_open = false;

    std::unique_ptr<CommandChunk> chunk;
    std::function<void()> on_submit;

    State state;

    /// The render pass is requested and nothing is recorded in it yet
    bool pass_begin_pending = false;
    u32 pending_clear_mask = 0;
    VkRenderPass pending_renderpass = nullptr;
    std::array<VkClearValue, 9> pending_clear_values{};

    std::vector<VkBuffer> written_buffers;
    bool all_buffers_written = false;

    u32 num_renderpass_images = 0;
    bool transform_feedback_counters_written = false;
    u64 render_pass_end_tick = 0;
    u64 record_epoch = 0;
    std::array<VkImage, 9> renderpass_images{};
    std::array<VkImageSubresourceRange, 9> renderpass_image_ranges{};

    std::queue<std::unique_ptr<CommandChunk>> work_queue;
    std::vector<std::unique_ptr<CommandChunk>> chunk_reserve;
    std::mutex execution_mutex;
    std::mutex reserve_mutex;
    std::mutex queue_mutex;
    /// WaitWorker waits here for an empty queue
    std::condition_variable_any event_cv;
    /// WaitWorker callers, guarded by queue_mutex
    u32 queue_waiters = 0;
    /// Chunks in work_queue, readable without queue_mutex. The worker sleeps on it.
    std::atomic<u32> pending_chunks{0};
    std::atomic<bool> worker_sleeping{false};
    std::jthread worker_thread;
};

} // namespace Vulkan
