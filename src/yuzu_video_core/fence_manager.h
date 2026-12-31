// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <queue>

#include <cstdint>
#include "yuzu_video_core/parallel_readback_copy.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"
#include "yuzu_video_core/gpu.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/host1x/syncpoint_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/recursive_mutex.h"
#include "video_settings.h"
#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
#include "yuzu_video_core/android/performance_hint.h"
#endif

namespace VideoCommon {

class FenceBase {
public:
    explicit FenceBase(bool is_stubbed_) : is_stubbed{is_stubbed_} {}

    bool IsStubbed() const {
        return is_stubbed;
    }

protected:
    bool is_stubbed;
};

template <typename Traits>
class FenceManager {
    using TFence = typename Traits::FenceType;
    using TTextureCache = typename Traits::TextureCacheType;
    using TBufferCache = typename Traits::BufferCacheType;
    using TQueryCache = typename Traits::QueryCacheType;
    static constexpr bool can_async_check = Traits::HAS_ASYNC_CHECK;

public:
    void SetLifetimeManager(ResourceLifetimeManager* manager) {
        std::unique_lock lock(ring_guard);
        delayed_destruction_ring.Attach(manager);
    }

    /// Notify the fence manager about a new frame
    void TickFrame() {
        std::unique_lock lock(ring_guard);
        delayed_destruction_ring.Tick();
    }

    // Unlike other fences, this one doesn't
    void SignalOrdering() {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<false>();
        }
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.AccumulateFlushes();
    }

    void SignalReference() {
        std::function<void()> do_nothing([] {});
        SignalFence(std::move(do_nothing));
    }

    /// Run func when the last fence already queued retires, without submitting a new fence.
    bool AttachToLastFence(std::function<void()>&& func) {
        if constexpr (can_async_check) {
            std::scoped_lock lock(guard);
            if (pending_operations.empty()) {
                return false;
            }
            pending_operations.back().emplace_back(std::move(func));
            return true;
        } else {
            return false;
        }
    }

    void SyncOperation(std::function<void()>&& func) {
        uncommitted_operations.emplace_back(std::move(func));
    }

    /// Run func when the work recorded so far completes. The next fence of any kind takes it, and the end of
    /// the command list or a wait submits one if none comes before.
    void SignalFenceAtListEnd(std::function<void()>&& func) {
        uncommitted_operations.emplace_back(std::move(func));
        has_unfenced_operations = true;
    }

    void SignalFence(std::function<void()>&& func, bool force_delay = false) {
        (void)SubmitFence(std::move(func), force_delay, false, nullptr);
    }

    // Query values and their slots must remain alive until GPU readbacks retire.
    // Empty submissions still complete inline, without a host GPU fence.
    void SignalQueryFence(std::function<void()>&& func) {
        (void)SubmitFence(std::move(func), true, true, nullptr);
    }

    void SignalMemoryOperationFence(std::function<void()>&& func) {
        const bool completed_inline = SubmitFence(std::move(func), true, true, nullptr);
        if constexpr (!can_async_check) {
            if (!completed_inline) {
                TryReleasePendingFences<true>();
            }
        }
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
    void WaitForFence() {
        // Fence submission has one GPU-thread producer; keep its waiter alive through notify_one.
        wait_finished.store(false, std::memory_order_relaxed);

        const bool completed_inline = SubmitFence({}, true, true, &wait_finished);
        if (completed_inline) {
            return;
        }

        if constexpr (!can_async_check) {
            TryReleasePendingFences<true>();
        }

#if defined(__ANDROID__) && defined(NXEMU_ENABLE_ANDROID_GPU_THREAD_ADPF)
        const Common::Android::PerformanceHintWait hint_wait;
#endif
        wait_finished.wait(false, std::memory_order_acquire);
    }

    void WaitPendingFences(bool force) {
        // A guest may poll a query before submitting its next command list.
        // The forced asynchronous path already submits a fence in WaitForFence().
        if ((!force || !can_async_check) &&
            (query_cache.HasUnfencedReports() || has_unfenced_operations)) {
            SignalReference();
        }
        if constexpr (!can_async_check) {
            TryReleasePendingFences<true>();
        } else if (force) {
            WaitForFence();
        }
    }

protected:
    explicit FenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_,
                          TTextureCache& texture_cache_, TBufferCache& buffer_cache_,
                          TQueryCache& query_cache_)
        : rasterizer{rasterizer_}, gpu{gpu_}, syncpoint_manager{gpu.Host1x().GetSyncpointManager()},
          texture_cache{texture_cache_}, buffer_cache{buffer_cache_}, query_cache{query_cache_} {
        if constexpr (can_async_check) {
            fence_thread =
                std::jthread([this](std::stop_token token) { ReleaseThreadFunc(token); });
        }
    }

    virtual ~FenceManager() {
        if constexpr (can_async_check) {
            {
                // Under the lock, or the thread can miss it between its check and its wait.
                std::scoped_lock lock(guard);
                fence_thread.request_stop();
            }
            cv.notify_all();
            fence_thread.join();
        }
    }

    /// Creates a Fence Interface, does not create a backend fence if 'is_stubbed' is
    /// true
    virtual TFence CreateFence(bool is_stubbed) = 0;
    /// Queues a fence into the backend if the fence isn't stubbed.
    virtual void QueueFence(TFence& fence) = 0;
    /// Notifies that the backend fence has been signaled/reached in host GPU.
    virtual bool IsFenceSignaled(TFence& fence) const = 0;
    /// Waits until a fence has been signalled by the host GPU.
    virtual void WaitFence(TFence& fence) = 0;

    VideoCore::RasterizerInterface& rasterizer;
    Tegra::GPU& gpu;
    Tegra::Host1x::SyncpointManager& syncpoint_manager;
    TTextureCache& texture_cache;
    TBufferCache& buffer_cache;
    TQueryCache& query_cache;

private:
    static void CompleteWaiter(std::atomic<bool>* waiter) {
        if (waiter == nullptr) {
            return;
        }
        waiter->store(true, std::memory_order_release);
        if constexpr (can_async_check) {
            waiter->notify_one();
        }
    }

    bool SubmitFence(std::function<void()>&& func, bool force_delay,
                     bool allow_stub_fast_path, std::atomic<bool>* waiter) {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<false>();
        }
        // This fence takes every uncommitted operation
        has_unfenced_operations = false;

        // Preparing query writes can checkpoint an active counter and enqueue a
        // readback even when no guest report was pending. Decide whether a real
        // GPU fence is needed only after that work has been materialized.
        query_cache.PrepareAsyncFlushes();
        const bool should_flush = ShouldFlush();
        CommitAsyncFlushes();
        // Read after the commit, which can leave a rare readback unprotected
        const bool unprotected_image_flush = HasUnprotectedImageFlushes();

        if constexpr (can_async_check) {
            guard.lock();
        }

        // Ordinary fences and query housekeeping also occupy the queue after
        // their completion signal has run inline. Only a readback or an earlier
        // delayed signal requires Normal to defer this completion signal. Where pending
        // readbacks fault on CPU access, a readback alone does not either.
        const bool unprotected_flush =
            should_flush && (!buffer_cache.PendingDownloadsProtected() || unprotected_image_flush);
        const bool delay_fence = force_delay || Settings::IsGpuReadbackExact() ||
                                 unprotected_flush || pending_delayed_fences != 0;

        const bool can_complete_stub_inline =
            allow_stub_fast_path && delay_fence && !should_flush && fences.empty() &&
            pending_operations.empty() && !fence_in_flight;

        if (can_complete_stub_inline) {
            std::deque<std::function<void()>> operations = std::move(uncommitted_operations);
            if (func) {
                operations.emplace_back(std::move(func));
            }

            if constexpr (can_async_check) {
                // Keep later submissions behind the inline retirement.
                fence_in_flight = true;
                guard.unlock();
            }

            // Retire the logical flush slot inline when no older fence exists.
            PopAsyncFlushes();
            for (std::function<void()>& operation : operations) {
                operation();
            }
            rasterizer.InvalidateGPUCache();

            if constexpr (can_async_check) {
                bool has_pending_fences;
                {
                    std::scoped_lock lock(guard);
                    fence_in_flight = false;
                    has_pending_fences = !fences.empty();
                }
                if (has_pending_fences) {
                    cv.notify_one();
                }
            }
            return true;
        }

        TFence new_fence = CreateFence(!should_flush);
        if (delay_fence && func) {
            uncommitted_operations.emplace_back(std::move(func));
        }
        pending_operations.emplace_back(std::move(uncommitted_operations));
        pending_waiters.emplace_back(waiter);
        QueueFence(new_fence);
        if (!delay_fence && func) {
            func();
        }
        fences.push(std::move(new_fence));
        if (delay_fence) {
            // Count through the last delayed signal, including an entry already
            // owned by the worker. Later inline-only queue entries cannot keep
            // Normal on the delayed path once this prefix has retired.
            pending_delayed_fences = fences.size() + (fence_in_flight ? 1 : 0);
        }
        if (should_flush) {
            rasterizer.FlushCommands();
        }
        if constexpr (can_async_check) {
            guard.unlock();
            cv.notify_one();
        }
        rasterizer.InvalidateGPUCache();
        return false;
    }

    template <bool force_wait>
    void TryReleasePendingFences() {
        while (!fences.empty()) {
            TFence& current_fence = fences.front();
            if (ShouldWait() && !IsFenceSignaled(current_fence)) {
                if constexpr (force_wait) {
                    WaitFence(current_fence);
                } else {
                    return;
                }
            }
            PopAsyncFlushes();
            std::deque<std::function<void()>> operations = std::move(pending_operations.front());
            pending_operations.pop_front();
            std::atomic<bool>* waiter = pending_waiters.front();
            pending_waiters.pop_front();
            for (std::function<void()>& operation : operations) {
                operation();
            }
            {
                std::unique_lock lock(ring_guard);
                delayed_destruction_ring.Push(std::move(current_fence));
            }
            fences.pop();
            if (pending_delayed_fences != 0) {
                --pending_delayed_fences;
            }
            CompleteWaiter(waiter);
        }
    }

    void ReleaseThreadFunc(std::stop_token stop_token) {
        // Join readback helpers before exiting the DLL thread, outside CRT TLS
        // destruction and its Windows loader lock. All early returns unwind it.
        Common::ReadbackCopyContext readback_context;
        // Cleanup
        Common::SetCurrentThreadName("GPUFencingThread");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);

        TFence current_fence;
        std::deque<std::function<void()>> current_operations;
        std::atomic<bool>* current_waiter{};
        while (!stop_token.stop_requested()) {
            {
                std::unique_lock lock(guard);
                cv.wait(lock, [&] {
                    return stop_token.stop_requested() || (!fence_in_flight && !fences.empty());
                });
                if (stop_token.stop_requested()) [[unlikely]] {
                    return;
                }
                current_fence = std::move(fences.front());
                current_operations = std::move(pending_operations.front());
                current_waiter = pending_waiters.front();
                fences.pop();
                pending_operations.pop_front();
                pending_waiters.pop_front();
                fence_in_flight = true;
            }
            if (!current_fence->IsStubbed()) {
                WaitFence(current_fence);
            }
            PopAsyncFlushes();
            for (std::function<void()>& operation : current_operations) {
                operation();
            }
            {
                std::unique_lock lock(ring_guard);
                delayed_destruction_ring.Push(std::move(current_fence));
            }
            {
                std::scoped_lock lock(guard);
                fence_in_flight = false;
                if (pending_delayed_fences != 0) {
                    --pending_delayed_fences;
                }
            }
            // Complete after retirement to avoid SMO-to-SMO stub convoys.
            CompleteWaiter(current_waiter);
            current_waiter = nullptr;
        }
    }

    bool ShouldWait() const {
        Common::ScopedLockBoth lock{buffer_cache.mutex, texture_cache.mutex};
        return texture_cache.ShouldWaitAsyncFlushes() || buffer_cache.ShouldWaitAsyncFlushes() ||
               query_cache.ShouldWaitAsyncFlushes();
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

    std::queue<TFence> fences;
    std::deque<std::function<void()>> uncommitted_operations;
    bool has_unfenced_operations{};
    std::deque<std::deque<std::function<void()>>> pending_operations;
    std::deque<std::atomic<bool>*> pending_waiters;
    bool fence_in_flight{};
    // Number of queued/in-flight fences through the last delayed signal.
    // Guarded by guard on the asynchronous path; cleared only after callbacks.
    size_t pending_delayed_fences{};
    std::atomic<bool> wait_finished{};

    std::mutex guard;
    std::mutex ring_guard;
    std::condition_variable cv;

    std::jthread fence_thread;

    TimelineDestructionQueue<TFence, 8> delayed_destruction_ring;
};

} // namespace VideoCommon
