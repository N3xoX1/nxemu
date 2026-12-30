// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#include "module_common/log.h"
#include "yuzu_video_core/fence_profile.h"
#include "yuzu_video_core/frame_log.h"
#include <cstdint>
#include "yuzu_video_core/parallel_readback_copy.h"
#include "common/performance_capture.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/host1x/syncpoint_manager.h"
#include "yuzu_video_core/lock_order.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/recursive_mutex.h"
#include "video_settings.h"
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
#include "yuzu_video_core/android/performance_hint.h"
#endif

namespace VideoCommon {

/// Scheduler::SubmitForFence() submits the recorded work and returns the tick that covers it.
template <typename Traits>
class FenceManager {
    using TScheduler = typename Traits::SchedulerType;
    using TTextureCache = typename Traits::TextureCacheType;
    using TBufferCache = typename Traits::BufferCacheType;
    using TQueryCache = typename Traits::QueryCacheType;

    /// A stub covers no GPU work: it only keeps its place in the order.
    struct Fence {
        uint64_t tick{};
        bool is_stub{true};
    };

public:
    explicit FenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_,
                          TTextureCache& texture_cache_, TBufferCache& buffer_cache_,
                          TQueryCache& query_cache_, TScheduler& scheduler_)
        : rasterizer{rasterizer_}, syncpoint_manager{gpu_.Host1x().GetSyncpointManager()},
          texture_cache{texture_cache_}, buffer_cache{buffer_cache_}, query_cache{query_cache_},
          scheduler{scheduler_}, capture{gpu_.PerformanceCaptureState()},
          fence_thread{[this](std::stop_token token) { ReleaseThreadFunc(token); }} {}

    ~FenceManager() {
        {
            // Under the lock, or the thread can miss it between its check and its wait.
            std::scoped_lock lock(guard);
            fence_thread.request_stop();
        }
        cv.notify_all();
        fence_thread.join();
    }

    FenceManager(const FenceManager&) = delete;
    FenceManager& operator=(const FenceManager&) = delete;

    void TickFrame() {
        if (!profiling) {
            return;
        }
        std::string report;
        {
            std::scoped_lock lock{guard};
            profile.Frame();
            report = profile.Report(FenceProfile::Clock::now());
        }
        if (!report.empty()) {
            LOG_INFO(HW_GPU, "Guest fences per frame: {}", report);
        }
    }

    void SignalOrdering() {
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.AccumulateFlushes();
    }

    void SignalReference() {
        std::function<void()> do_nothing([] {});
        SignalFence(std::move(do_nothing));
    }

    /// Run func when the last fence already queued retires, without submitting a new fence.
    bool AttachToLastFence(std::function<void()>&& func) {
        std::scoped_lock lock(guard);
        if (queue.empty()) {
            return false;
        }
        queue.back().operations.emplace_back(std::move(func));
        return true;
    }

    void SyncOperation(std::function<void()>&& func) {
        uncommitted_operations.emplace_back(std::move(func));
    }

    void SignalFence(std::function<void()>&& func, bool force_delay = false) {
        (void)SubmitFence(std::move(func), force_delay, false, nullptr);
    }

    // Query values and their slots must remain alive until GPU readbacks retire.
    // Empty submissions still complete inline, without a host GPU fence.
    void SignalCompletedFence(std::function<void()>&& func) {
        (void)SubmitFence(std::move(func), true, true, nullptr);
    }

    void SignalSyncPoint(uint32_t value) {
        syncpoint_manager.IncrementGuest(value);
        std::function<void()> func([this, value] { syncpoint_manager.IncrementHost(value); });
        SignalFence(std::move(func));
    }

    void SignalSyncPointPassedAtDecode(uint32_t value) {
        syncpoint_manager.IncrementGuest(value);
        std::function<void()> func([this, value] { syncpoint_manager.IncrementCompleted(value); });
        SignalFence(std::move(func));
    }

    // Explicit synchronization remains blocking at every GPU accuracy level.
    void WaitForFence(bool track_smo = true) {
        Common::LockOrder::Wait(this, Common::LockOrder::FenceThread);
        PERF_CAPTURE_SCOPE(capture, fence_wait_call);
        const uint64_t smo_capture_epoch = track_smo ? PERF_CAPTURE_EPOCH(capture) : 0;
        // Fence submission has one GPU-thread producer; keep its waiter alive through notify_one.
        wait_finished.store(false, std::memory_order_relaxed);

        const bool completed_inline =
            SubmitFence({}, true, true, &wait_finished, track_smo, smo_capture_epoch);
        if (completed_inline) {
            return;
        }

#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        const Common::Android::PerformanceHintWait hint_wait;
#endif
        wait_finished.wait(false, std::memory_order_acquire);
    }

    void WaitPendingFences(bool force) {
        // A guest may poll a query before submitting its next command list.
        // The forced asynchronous path already submits a fence in WaitForFence().
        if (force) {
            WaitForFence(false);
        } else if (query_cache.HasUnfencedReports()) {
            SignalReference();
        }
    }

private:
    struct Entry {
        Fence fence;
        std::deque<std::function<void()>> operations;
        std::atomic<bool>* waiter{};
        FenceDelay delay{};
        FenceProfile::Clock::time_point queued{};
    };

    static void CompleteWaiter(std::atomic<bool>* waiter) {
        if (waiter == nullptr) {
            return;
        }
        waiter->store(true, std::memory_order_release);
        waiter->notify_one();
    }

    bool SubmitFence(std::function<void()>&& func, bool force_delay, bool allow_stub_fast_path,
                     std::atomic<bool>* waiter, [[maybe_unused]] bool track_smo = false,
                     [[maybe_unused]] uint64_t smo_capture_epoch = 0) {
        // Preparing query writes can checkpoint an active counter and enqueue a
        // readback even when no guest report was pending. Decide whether a real
        // GPU fence is needed only after that work has been materialized.
        query_cache.PrepareAsyncFlushes();
        if (texture_cache.ReadsBackForCpu()) {
            std::scoped_lock lock{texture_cache.mutex};
            texture_cache.QueueDownloadsForCpu();
        }
        const bool should_flush = ShouldFlush();
        if (auto w = PERF_CAPTURE_WRITE(capture)) {
            w.Add(should_flush ? PerformanceCounter::fence_should_flush_true : PerformanceCounter::fence_should_flush_false);
        }
        CommitAsyncFlushes();
        // Read after the commit, which can leave a rare readback unprotected
        const bool unprotected_image_flush = HasUnprotectedImageFlushes();

        std::unique_lock lock{guard};

        // Ordinary fences and query housekeeping also occupy the queue after
        // their completion signal has run inline. Only a readback or an earlier
        // delayed signal requires Normal to defer this completion signal. Where pending
        // readbacks fault on CPU access, a readback alone does not either.
        const bool unprotected_flush =
            should_flush && (!buffer_cache.PendingDownloadsProtected() || unprotected_image_flush);
        const FenceDelay delay = force_delay                       ? FenceDelay::Requested
                                 : Settings::IsGpuReadbackExact()  ? FenceDelay::Exact
                                 : unprotected_flush               ? FenceDelay::Readback
                                 : pending_delayed_fences != 0     ? FenceDelay::Behind
                                                                   : FenceDelay::None;
        const bool delay_fence = delay != FenceDelay::None;

        const bool can_complete_stub_inline =
            allow_stub_fast_path && delay_fence && !should_flush && queue.empty() &&
            !fence_in_flight;

        if (can_complete_stub_inline) {
            if (track_smo) {
                if (auto w = PERF_CAPTURE_WRITE_EPOCH(capture, smo_capture_epoch)) {
                    w.Add(PerformanceCounter::smo_requests);
                    w.Add(PerformanceCounter::smo_stub_inline);
                }
            }
            std::deque<std::function<void()>> operations = std::move(uncommitted_operations);
            if (func) {
                operations.emplace_back(std::move(func));
            }

            // Keep later submissions behind the inline retirement.
            fence_in_flight = true;
            lock.unlock();

            // Retire the logical flush slot inline when no older fence exists.
            PopAsyncFlushes();
            for (std::function<void()>& operation : operations) {
                operation();
            }
            rasterizer.InvalidateGPUCache();

            lock.lock();
            fence_in_flight = false;
            const bool has_pending_fences = !queue.empty();
            lock.unlock();
            if (has_pending_fences) {
                cv.notify_one();
            }
            return true;
        }

        if (track_smo) {
            if (auto w = PERF_CAPTURE_WRITE_EPOCH(capture, smo_capture_epoch)) {
                w.Add(PerformanceCounter::smo_requests);
                w.Add(should_flush ? PerformanceCounter::smo_real_fences
                                   : PerformanceCounter::smo_stub_queued);
            }
        }
        if (delay_fence && func) {
            uncommitted_operations.emplace_back(std::move(func));
        }
        Entry& entry = queue.emplace_back(Entry{
            .fence{},
            .operations = std::exchange(uncommitted_operations, {}),
            .waiter = waiter,
            .delay = delay,
        });
        if (profiling) {
            profile.Queued(delay);
            entry.queued = FenceProfile::Clock::now();
        }
        if (should_flush) {
            entry.fence = {scheduler.SubmitForFence(), false};
        }
        if (!delay_fence && func) {
            func();
        }
        PERF_CAPTURE_MAX(capture, fence_queue_depth_max, queue.size());
        if (delay_fence) {
            // Count through the last delayed signal, including an entry already
            // owned by the worker. Later inline-only queue entries cannot keep
            // Normal on the delayed path once this prefix has retired.
            pending_delayed_fences = queue.size() + (fence_in_flight ? 1 : 0);
        }
        if (should_flush) {
            PERF_CAPTURE_ADD(capture, fence_flush_requests, 1);
            rasterizer.FlushCommands();
        }
        lock.unlock();
        cv.notify_one();
        rasterizer.InvalidateGPUCache();
        return false;
    }

    void ReleaseThreadFunc(std::stop_token stop_token) {
        // Join readback helpers before exiting the DLL thread, outside CRT TLS
        // destruction and its Windows loader lock. All early returns unwind it.
        Common::ReadbackCopyContext readback_context;
        // Cleanup
        Common::SetCurrentThreadName("GPUFencingThread");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);

        while (!stop_token.stop_requested()) {
            Entry current;
            {
                std::unique_lock lock(guard);
                cv.wait(lock, [&] {
                    return stop_token.stop_requested() || (!fence_in_flight && !queue.empty());
                });
                if (stop_token.stop_requested()) [[unlikely]] {
                    return;
                }
                current = std::move(queue.front());
                queue.pop_front();
                fence_in_flight = true;
            }
            const Common::LockOrder::Role role{this, Common::LockOrder::FenceThread};
            if (!current.fence.is_stub) {
                scheduler.Wait(current.fence.tick);
            }
            PopAsyncFlushes();
            for (std::function<void()>& operation : current.operations) {
                operation();
            }
            {
                std::scoped_lock lock(guard);
                fence_in_flight = false;
                if (profiling && current.delay != FenceDelay::None) {
                    profile.Retired(current.delay, FenceProfile::Clock::now() - current.queued);
                }
                if (pending_delayed_fences != 0) {
                    --pending_delayed_fences;
                }
            }
            // Complete after retirement to avoid SMO-to-SMO stub convoys.
            CompleteWaiter(current.waiter);
        }
    }

    bool ShouldFlush() const {
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        return texture_cache.HasUncommittedFlushes() || buffer_cache.HasUncommittedFlushes() ||
               query_cache.HasUncommittedFlushes();
    }

    bool HasUnprotectedImageFlushes() const {
        std::scoped_lock lock{texture_cache.mutex};
        return texture_cache.LastCommitUnprotected();
    }

    void PopAsyncFlushes() {
        const FrameLog::Part frame_part{FrameTime::Readback};
        {
            std::scoped_lock lock{texture_cache.mutex};
            texture_cache.PopAsyncFlushes();
        }
        {
            std::scoped_lock lock{buffer_cache.mutex};
            buffer_cache.PopAsyncFlushes();
        }
        // Page protection changes, out of the mutex the CPU threads wait for
        buffer_cache.ApplyQueuedReleases();
        query_cache.PopAsyncFlushes();
    }

    void CommitAsyncFlushes() {
        {
            Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
            texture_cache.CommitAsyncFlushes();
            buffer_cache.CommitAsyncFlushes();
        }
        query_cache.CommitAsyncFlushes();
    }

    VideoCore::RasterizerInterface& rasterizer;
    Tegra::Host1x::SyncpointManager& syncpoint_manager;
    TTextureCache& texture_cache;
    TBufferCache& buffer_cache;
    TQueryCache& query_cache;
    TScheduler& scheduler;
    PerformanceCaptureSharedState& capture;

    std::deque<std::function<void()>> uncommitted_operations;
    std::deque<Entry> queue;
    bool fence_in_flight{};
    // Number of queued/in-flight fences through the last delayed signal.
    // Guarded by guard; cleared only after callbacks.
    size_t pending_delayed_fences{};
    std::atomic<bool> wait_finished{};
    const bool profiling{FenceProfile::IsRequested()};
    FenceProfile profile;

    std::mutex guard;
    std::condition_variable cv;

    // Last: the thread uses everything above
    std::jthread fence_thread;
};

} // namespace VideoCommon
