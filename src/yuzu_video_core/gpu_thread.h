// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "common/bounded_threadsafe_queue.h"
#include "common/polyfill_thread.h"
#include "common/stack_thread.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/framebuffer_config.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/loading_detector.h"
#include "yuzu_video_core/mapping_changes.h"

namespace Tegra {
struct FramebufferConfig;
namespace Control {
class Scheduler;
}
} // namespace Tegra

namespace Core {
class System;
} // namespace Core

namespace VideoCore {
class RasterizerInterface;
class RendererBase;
} // namespace VideoCore

namespace VideoCommon::GPUThread {

/// Command to signal to the GPU thread that a command list is ready for processing
struct SubmitListCommand final {
    explicit SubmitListCommand(int32_t channel_, Tegra::CommandList&& entries_)
        : channel{channel_}, entries{std::move(entries_)} {}

    int32_t channel;
    Tegra::CommandList entries;
};

/// Command to signal to the GPU thread to flush a region
struct FlushRegionCommand final {
    explicit constexpr FlushRegionCommand(DAddr addr_, uint64_t size_) : addr{addr_}, size{size_} {}

    DAddr addr;
    uint64_t size;
};

/// Command to signal to the GPU thread to invalidate a region
struct InvalidateRegionCommand final {
    explicit constexpr InvalidateRegionCommand(DAddr addr_, uint64_t size_) : addr{addr_}, size{size_} {}

    DAddr addr;
    uint64_t size;
};

/// Command to signal to the GPU thread to flush and invalidate a region
struct FlushAndInvalidateRegionCommand final {
    explicit constexpr FlushAndInvalidateRegionCommand(DAddr addr_, uint64_t size_)
        : addr{addr_}, size{size_} {}

    DAddr addr;
    uint64_t size;
};

/// Command to make the gpu look into pending requests
struct GPUTickCommand final {};

/// Command to apply the changes of the GPU address spaces asked for before a submission
struct ApplyMappingsCommand final {
    uint64_t submission;
};

using CommandData =
    std::variant<std::monostate, SubmitListCommand, FlushRegionCommand, InvalidateRegionCommand,
                 FlushAndInvalidateRegionCommand, GPUTickCommand, ApplyMappingsCommand>;

struct CommandDataContainer {
    CommandDataContainer() = default;

    explicit CommandDataContainer(CommandData&& data_, uint64_t next_fence_, bool block_)
        : data{std::move(data_)}, fence{next_fence_}, block(block_) {}

    CommandData data;
    uint64_t fence{};
    bool block{};
};

/// Work queue from the decode thread to the GPU thread, run in order. Without the decode thread
/// the work runs at once.
class BackQueue final {
public:
    using Work = std::function<void()>;

    bool IsThreaded() const {
        return threaded;
    }

    using WriteRanges = std::vector<std::pair<DAddr, DAddr>>;
    enum class Writes { Anywhere, AddedRanges, Nothing };

    /// Decode thread: queues work. Runs it at once without the decode thread.
    void Push(Work&& work, Writes writes = Writes::Anywhere);

    /// Decode thread, without a lock: only it adds and reads the write ranges
    void AddWrites(const WriteRanges& ranges);
    bool MayWrite(DAddr begin, DAddr end);
    /// False when no queued work may write guest memory
    bool MayWriteAny();

    /// Decode thread: waits until the GPU thread has run all queued work
    void WaitIdle();

    /// Decode thread
    bool IsIdle() const {
        return !threaded || done_spin.load(std::memory_order_acquire) >=
                                pushed_spin.load(std::memory_order_relaxed);
    }

    /// Decode thread: the GPU thread sleeps, or runs the last work it has
    bool IsRunningOut() const {
        return pushed_spin.load(std::memory_order_relaxed) -
                   run_spin.load(std::memory_order_relaxed) <= 1;
    }

    /// Decode thread: runs `func` on the GPU thread and waits for completion.
    template <typename Func>
    void RunExclusive(Func&& func) {
        if (!threaded) {
            func();
            return;
        }
        Push([&func] { func(); });
        WaitIdle();
    }

    /// GPU thread: takes all queued work, false when woken without any
    bool PopWait(std::deque<Work>& out, std::stop_token stop_token, const std::atomic<bool>& wake,
                 const std::atomic<bool>& service);
    /// GPU thread: after each work item, so MayWrite sees progress within a batch
    void MarkRun();
    void FinishMany(uint64_t count);
    void Notify();
    void Stop();

private:
    struct QueuedWrite {
        DAddr begin;
        DAddr end;
        uint64_t push;
    };
    void DropFinishedWrites(uint64_t finished);
    void ClearWrites();

    friend class ThreadManager;

    bool threaded{};
    std::mutex mutex;
    std::condition_variable_any cv;
    std::condition_variable_any idle_cv;
    std::deque<Work> items;
    uint64_t pushed{};
    uint64_t done{};
    /// Disjoint intervals sorted by begin; each carries the latest push that wrote into it
    std::vector<QueuedWrite> queued_writes;
    /// Smallest and largest push among active queued_writes (O(1) fast paths in DropFinishedWrites)
    uint64_t min_write_push{~uint64_t{0}};
    uint64_t last_write_push{};
    /// Bounds of queued_writes
    DAddr writes_begin{~DAddr{}};
    DAddr writes_end{};
    uint64_t anywhere_until_push{};
    bool stopping{};
    /// The GPU thread sleeps in PopWait, under `mutex`
    bool back_waiting{};
    std::atomic<uint64_t> run_spin{};
    /// Mirrors of the counters, so WaitIdle can return without the lock
    std::atomic<uint64_t> pushed_spin{};
    std::atomic<uint64_t> done_spin{};
};

/// Struct used to synchronize the GPU thread
struct SynchState final {
    using CommandQueue = Common::MPSCQueue<CommandDataContainer>;
    // Mapping notifications may download images and record renderer commands.
    // They must not race the GPU command/composite producer.
    Common::NamedRecursiveMutex execution_mutex{Common::LockOrder::GpuExecution};
    /// Held by the decode thread while it runs a command
    Common::NamedRecursiveMutex decode_mutex{"GPU decode"};
    BackQueue back;
    Tegra::MappingChanges mapping_changes;
    std::mutex write_lock;
    CommandQueue queue;
    uint64_t last_fence{};
    std::atomic<uint64_t> signaled_fence{};
    bool stopping{};
    std::condition_variable_any cv;
    std::atomic<bool> composite_ready{};
    std::atomic<bool> service_ready{};
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
    std::atomic<int32_t> decode_tid{};
    std::atomic<int64_t> decode_work_ns{};
    std::atomic<bool> adpf_active{};
#endif

    void NotifyComposite() {
        if (!composite_ready.exchange(true, std::memory_order_release)) {
            Wake();
        }
    }

    void NotifyService() {
        if (!service_ready.exchange(true, std::memory_order_release)) {
            Wake();
        }
    }

    void Wake() {
        if (back.IsThreaded()) {
            back.Notify();
        } else {
            queue.NotifyConsumer();
        }
    }
};

/// Class used to manage the GPU thread
class ThreadManager final {
public:
    explicit ThreadManager(Tegra::GPU & gpu_, bool is_async_);
    ~ThreadManager();

    void StartThread(VideoCore::RendererBase& renderer, Tegra::Control::Scheduler& scheduler);

    /// Stops and joins the GPU thread, if it was started.
    void StopThread();

    /// Push GPU command entries to be processed
    void SubmitList(int32_t channel, Tegra::CommandList&& entries);

    /// Notify rasterizer that any caches of the specified region should be flushed to Switch memory
    void FlushRegion(DAddr addr, uint64_t size);

    /// Notify rasterizer that any caches of the specified region should be invalidated
    void InvalidateRegion(DAddr addr, uint64_t size);

    /// Notify rasterizer that any caches of the specified region should be flushed and invalidated
    void FlushAndInvalidateRegion(DAddr addr, uint64_t size);

    void TickGPU();

    /// The same, but never waits, also in synchronous GPU mode
    void WakeGPU();

    /// Fence the command queue before publishing a capture callback to TickWork.
    void WaitForSubmittedCommands() {
        PushCommand(GPUTickCommand{}, true);
    }

    void WakeForService() {
        state->NotifyService();
    }

    /// Returns true when the GPU thread has executed every command pushed so far
    bool IsIdle() const;

    /// Excludes the decode thread and the GPU thread, after the GPU thread has run all the
    /// work the decode thread queued.
    Tegra::ExecutionLock LockExecution();

    /// Changes a GPU address space for the commands submitted after this call
    void ChangeMapping(const Tegra::MappingChange& change);

    BackQueue& Back() {
        return state->back;
    }

    std::weak_ptr<SynchState> Wakeup() const { return state; }

    bool TakeCompositeReady() {
        return state->composite_ready.exchange(false, std::memory_order_acquire);
    }

private:
    /// Pushes a command to be executed by the GPU thread
    uint64_t PushCommand(CommandData&& command_data, bool block = false);
    uint64_t Push(CommandData&& command_data, bool block);

    Tegra::GPU & gpu;
    const bool is_async;
    VideoCore::RasterizerInterface* rasterizer = nullptr;
    std::mutex loading_mutex;
    /// Told when the game loads. Null while the thread is stopped.
    VideoCore::RendererBase* loading_listener = nullptr;
    LoadingDetector loading_detector;

    std::shared_ptr<SynchState> state{std::make_shared<SynchState>()};
    Common::StackThread thread;
    std::jthread decode_thread;
};

} // namespace VideoCommon::GPUThread
