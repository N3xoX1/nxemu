// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T10 (G1.1): Multi-queue timeline-native Resource Lifetime & Memory Budget Manager.
// Enforces contract invariant I4: no host resource is destroyed or reused before every
// referencing GPU queue submission and parallel recording batch has completed.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace VideoCommon {

/// Host queue classes for multi-queue timeline tracking (Switch 1 Graphics + Switch 2 AsyncCompute/Transfer).
enum class QueueId : std::uint8_t {
    Graphics = 0,
    AsyncCompute = 1,
    Transfer = 2,
    Auxiliary = 3,
    Count = 4,
};

inline constexpr std::size_t kMaxLifetimeQueues = static_cast<std::size_t>(QueueId::Count);

/// Multi-queue timeline frontier. A tick of 0 on a queue means no dependency on that queue.
struct TimelinePoint {
    std::array<std::uint64_t, kMaxLifetimeQueues> ticks{};

    constexpr TimelinePoint() = default;

    static constexpr TimelinePoint Single(QueueId queue, std::uint64_t tick) noexcept {
        TimelinePoint pt;
        pt.ticks[static_cast<std::size_t>(queue)] = tick;
        return pt;
    }

    constexpr void Set(QueueId queue, std::uint64_t tick) noexcept {
        ticks[static_cast<std::size_t>(queue)] = tick;
    }

    [[nodiscard]] constexpr std::uint64_t Get(QueueId queue) const noexcept {
        return ticks[static_cast<std::size_t>(queue)];
    }

    /// Component-wise maximum: satisfied only when both `this` and `other` have completed.
    constexpr void Merge(const TimelinePoint& other) noexcept {
        for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
            if (other.ticks[i] > ticks[i]) {
                ticks[i] = other.ticks[i];
            }
        }
    }

    [[nodiscard]] constexpr bool Empty() const noexcept {
        for (const std::uint64_t t : ticks) {
            if (t != 0) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] constexpr bool IsSatisfiedBy(const TimelinePoint& completed) const noexcept {
        for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
            if (ticks[i] != 0 && completed.ticks[i] < ticks[i]) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] constexpr bool operator==(const TimelinePoint&) const noexcept = default;
};

/// Memory pressure state reported by ResourceLifetimeManager for LRU eviction hooks.
enum class MemoryPressure : std::uint8_t {
    Normal = 0,
    SoftLimit = 1,
    HardLimit = 2,
};

struct MemoryBudget {
    std::uint64_t soft_limit_bytes = 0;
    std::uint64_t hard_limit_bytes = 0;
};

struct LifetimeStats {
    std::uint64_t retired_objects = 0;
    std::uint64_t reclaimed_objects = 0;
    std::uint64_t pending_objects = 0;
    std::uint64_t pending_bytes = 0;
    std::uint64_t live_tracked_bytes = 0;
    std::uint32_t active_batch_recorders = 0;
    std::uint64_t timeline_refreshes = 0;
};

/// Central multi-queue timeline & deferred-destruction coordinator (roadmap T10 / G1.1).
///
/// Backends bind each active queue's current/completed ticks (and optional refresh hook).
/// Individual caches may either retire arbitrary deleters directly into this manager or
/// attach a zero-allocation `TimelineDestructionQueue<T>` to it.
class ResourceLifetimeManager {
public:
    using RefreshFn = std::function<std::uint64_t()>;
    using CurrentTickFn = std::function<std::uint64_t()>;
    using Destroyer = std::function<void()>;

    ResourceLifetimeManager() = default;
    ~ResourceLifetimeManager();

    ResourceLifetimeManager(const ResourceLifetimeManager&) = delete;
    ResourceLifetimeManager& operator=(const ResourceLifetimeManager&) = delete;

    /// Binds lock-free external atomic tick counters for a queue (zero-mutex live reads, never stale).
    void BindQueueAtomics(QueueId queue, const std::atomic<std::uint64_t>* current_tick_ptr,
                          const std::atomic<std::uint64_t>* completed_tick_ptr,
                          RefreshFn poll_refresh_fn = {});

    /// Binds callbacks for a queue (optional; callers may also push ticks via UpdateTimeline).
    void BindQueue(QueueId queue, CurrentTickFn current_fn, RefreshFn completed_fn,
                   RefreshFn poll_refresh_fn = {});

    /// Updates a queue's active recording tick and last known GPU-completed tick.
    void UpdateTimeline(QueueId queue, std::uint64_t current_tick,
                        std::uint64_t completed_tick) noexcept;

    /// Advances only the completed tick for a queue (monotonic; never regresses).
    void AdvanceCompleted(QueueId queue, std::uint64_t completed_tick) noexcept;

    /// Advances only the current (recording) tick for a queue (monotonic).
    void SetCurrentTick(QueueId queue, std::uint64_t current_tick) noexcept;

    /// Refreshes all bound queues via their poll callbacks (e.g. vkGetSemaphoreCounterValue).
    void RefreshTimelines();

    /// Captures the current frontier across all active queues (lock-free when ticks are pushed).
    [[nodiscard]] TimelinePoint CaptureCurrentPoint() const noexcept;

    /// Captures the last known GPU-completed frontier across all active queues.
    [[nodiscard]] TimelinePoint CaptureCompletedPoint() const noexcept;

    /// True iff `point` has completed on every referenced queue AND no pre-retirement recording
    /// batch still holds a lease.
    [[nodiscard]] bool IsComplete(const TimelinePoint& point,
                                  std::uint64_t required_recorder_epoch = 0) const noexcept;

    /// RAII lease held by T2 parallel recording workers while encoding a batch.
    /// Resources retired while a batch is recording cannot be freed until that batch ends
    /// and its submitted timeline point completes.
    class BatchLease {
    public:
        BatchLease() = default;
        explicit BatchLease(ResourceLifetimeManager& owner) noexcept : m_owner(&owner) {
            m_owner->BeginRecordingBatch();
        }
        ~BatchLease() {
            Release();
        }
        BatchLease(BatchLease&& other) noexcept : m_owner(std::exchange(other.m_owner, nullptr)) {}
        BatchLease& operator=(BatchLease&& other) noexcept {
            if (this != &other) {
                Release();
                m_owner = std::exchange(other.m_owner, nullptr);
            }
            return *this;
        }
        BatchLease(const BatchLease&) = delete;
        BatchLease& operator=(const BatchLease&) = delete;

        void Release() noexcept {
            if (m_owner) {
                m_owner->EndRecordingBatch();
                m_owner = nullptr;
            }
        }

    private:
        ResourceLifetimeManager* m_owner = nullptr;
    };

    [[nodiscard]] BatchLease AcquireBatchLease() noexcept {
        return BatchLease(*this);
    }

    void BeginRecordingBatch() noexcept;
    void EndRecordingBatch() noexcept;
    [[nodiscard]] std::uint64_t CurrentRecorderEpoch() const noexcept {
        return m_recorder_epoch.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint32_t ActiveRecorders() const noexcept {
        return m_active_recorders.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t CaptureRecorderEpochIfActive() const noexcept {
        return m_active_recorders.load(std::memory_order_acquire) != 0
                   ? m_recorder_epoch.load(std::memory_order_acquire)
                   : 0;
    }

    /// Retires an arbitrary host resource to be destroyed once `point` completes.
    void Retire(TimelinePoint point, Destroyer destroyer, std::uint64_t bytes_hint = 0);

    /// Retires an arbitrary host resource against the current multi-queue frontier.
    void RetireCurrent(Destroyer destroyer, std::uint64_t bytes_hint = 0);

    /// Destroys all generically retired entries whose timeline points have completed.
    /// If `refresh_if_pending` is true and entries remain pending, polls the host timelines first.
    std::size_t Collect(bool refresh_if_pending = false);

    /// Destroys every remaining generically retired entry unconditionally (call only after GPU idle / shutdown).
    void DrainAll();

    // --- Memory Budget & LRU Pressure Hooks ---
    void SetMemoryBudget(MemoryBudget budget) noexcept;
    [[nodiscard]] MemoryBudget GetMemoryBudget() const noexcept;
    void SetLiveTrackedBytes(std::uint64_t bytes) noexcept;
    void AddLiveTrackedBytes(std::int64_t delta) noexcept;
    void AccountPendingBytes(std::int64_t delta) noexcept;
    void AccountRetired(std::uint64_t count = 1) noexcept;
    void AccountReclaimed(std::uint64_t count = 1) noexcept;
    [[nodiscard]] MemoryPressure EvaluatePressure() const noexcept;
    [[nodiscard]] LifetimeStats GetStats() const noexcept;

private:
    struct RetiredEntry {
        TimelinePoint point;
        std::uint64_t recorder_epoch = 0;
        std::uint64_t bytes_hint = 0;
        Destroyer destroyer;
    };

    struct QueueBinding {
        CurrentTickFn current_fn;
        RefreshFn completed_fn;
        RefreshFn poll_refresh_fn;
    };

    std::array<std::atomic<std::uint64_t>, kMaxLifetimeQueues> m_current_ticks{};
    std::array<std::atomic<std::uint64_t>, kMaxLifetimeQueues> m_completed_ticks{};
    std::array<std::atomic<const std::atomic<std::uint64_t>*>, kMaxLifetimeQueues> m_current_ptrs{};
    std::array<std::atomic<const std::atomic<std::uint64_t>*>, kMaxLifetimeQueues> m_completed_ptrs{};
    std::array<std::atomic<bool>, kMaxLifetimeQueues> m_queue_active{};

    mutable std::mutex m_binding_mutex;
    std::array<QueueBinding, kMaxLifetimeQueues> m_bindings{};

    std::atomic<std::uint32_t> m_active_recorders{0};
    std::atomic<std::uint64_t> m_recorder_epoch{0};

    std::mutex m_retired_mutex;
    std::deque<RetiredEntry> m_retired;

    std::atomic<std::uint64_t> m_soft_limit_bytes{0};
    std::atomic<std::uint64_t> m_hard_limit_bytes{0};
    std::atomic<std::uint64_t> m_live_bytes{0};
    std::atomic<std::uint64_t> m_pending_bytes{0};
    std::atomic<std::uint64_t> m_retired_count{0};
    std::atomic<std::uint64_t> m_reclaimed_count{0};
    std::atomic<std::uint64_t> m_refresh_count{0};
};

/// Zero-allocation typed deferred-destruction queue backed by `ResourceLifetimeManager`.
/// Replaces fixed-tick `DelayedDestructionRing<T, N>` in BufferCache, TextureCache and FenceManager.
///
/// When attached to a `ResourceLifetimeManager`, objects are freed as soon as their exact GPU
/// timeline point completes (never too early on deep queues, never needlessly held for 8 frames).
/// When unattached (e.g. Null renderer or legacy unit tests), falls back to `FALLBACK_TICKS`.
template <typename T, std::size_t FALLBACK_TICKS = 8>
class TimelineDestructionQueue {
public:
    TimelineDestructionQueue() = default;
    explicit TimelineDestructionQueue(ResourceLifetimeManager* manager) noexcept
        : m_manager(manager) {}

    ~TimelineDestructionQueue() {
        Clear();
    }

    TimelineDestructionQueue(const TimelineDestructionQueue&) = delete;
    TimelineDestructionQueue& operator=(const TimelineDestructionQueue&) = delete;

    void Attach(ResourceLifetimeManager* manager) noexcept {
        m_manager = manager;
    }

    [[nodiscard]] ResourceLifetimeManager* Manager() const noexcept {
        return m_manager;
    }

    void Push(T&& object, std::uint64_t bytes_hint = 0) {
        if (m_manager) {
            const TimelinePoint pt = m_manager->CaptureCurrentPoint();
            const std::uint64_t epoch = m_manager->CaptureRecorderEpochIfActive();
            m_manager->AccountRetired(1);
            if (bytes_hint != 0) {
                m_manager->AccountPendingBytes(static_cast<std::int64_t>(bytes_hint));
            }
            m_timeline_entries.push_back(Entry{pt, epoch, bytes_hint, std::move(object)});
        } else {
            m_fallback_rings[m_fallback_index].push_back(std::move(object));
        }
    }

    void PushAt(TimelinePoint point, T&& object, std::uint64_t bytes_hint = 0) {
        if (m_manager) {
            const std::uint64_t epoch = m_manager->CaptureRecorderEpochIfActive();
            m_manager->AccountRetired(1);
            if (bytes_hint != 0) {
                m_manager->AccountPendingBytes(static_cast<std::int64_t>(bytes_hint));
            }
            m_timeline_entries.push_back(Entry{point, epoch, bytes_hint, std::move(object)});
        } else {
            m_fallback_rings[m_fallback_index].push_back(std::move(object));
        }
    }

    /// Reclaims all objects whose timeline point has completed (or advances the fallback ring).
    std::size_t Tick(bool refresh_if_pending = false) {
        if (!m_manager) {
            m_fallback_index = (m_fallback_index + 1) % FALLBACK_TICKS;
            const std::size_t count = m_fallback_rings[m_fallback_index].size();
            m_fallback_rings[m_fallback_index].clear();
            return count;
        }
        if (m_timeline_entries.empty()) {
            return 0;
        }
        std::size_t freed = ReclaimReady();
        if (refresh_if_pending && !m_timeline_entries.empty()) {
            m_manager->RefreshTimelines();
            freed += ReclaimReady();
        }
        return freed;
    }

    void Clear() {
        if (m_manager && !m_timeline_entries.empty()) {
            std::uint64_t total_bytes = 0;
            for (const Entry& e : m_timeline_entries) {
                total_bytes += e.bytes_hint;
            }
            m_manager->AccountReclaimed(m_timeline_entries.size());
            if (total_bytes != 0) {
                m_manager->AccountPendingBytes(-static_cast<std::int64_t>(total_bytes));
            }
        }
        m_timeline_entries.clear();
        for (auto& bucket : m_fallback_rings) {
            bucket.clear();
        }
    }

    [[nodiscard]] std::size_t PendingCount() const noexcept {
        if (m_manager) {
            return m_timeline_entries.size();
        }
        std::size_t total = 0;
        for (const auto& bucket : m_fallback_rings) {
            total += bucket.size();
        }
        return total;
    }

private:
    struct Entry {
        TimelinePoint point;
        std::uint64_t recorder_epoch = 0;
        std::uint64_t bytes_hint = 0;
        T object;
    };

    std::size_t ReclaimReady() {
        std::size_t freed = 0;
        std::uint64_t freed_bytes = 0;
        // Fast path: entries pushed in submission order pop from the front in O(1).
        while (!m_timeline_entries.empty()) {
            const Entry& front = m_timeline_entries.front();
            if (!m_manager->IsComplete(front.point, front.recorder_epoch)) {
                break;
            }
            freed_bytes += front.bytes_hint;
            m_timeline_entries.pop_front();
            ++freed;
        }
        // Out-of-order multi-queue entries: scan remaining items only if any remain and multi-queue
        // retirement could have placed an earlier-completing entry behind a slower queue.
        if (m_timeline_entries.size() > 1) {
            auto it = m_timeline_entries.begin() + 1;
            while (it != m_timeline_entries.end()) {
                if (m_manager->IsComplete(it->point, it->recorder_epoch)) {
                    freed_bytes += it->bytes_hint;
                    it = m_timeline_entries.erase(it);
                    ++freed;
                } else {
                    ++it;
                }
            }
        }
        if (freed != 0) {
            m_manager->AccountReclaimed(freed);
        }
        if (freed_bytes != 0) {
            m_manager->AccountPendingBytes(-static_cast<std::int64_t>(freed_bytes));
        }
        return freed;
    }

    ResourceLifetimeManager* m_manager = nullptr;
    std::deque<Entry> m_timeline_entries;
    std::size_t m_fallback_index = 0;
    std::array<std::vector<T>, FALLBACK_TICKS> m_fallback_rings;
};

} // namespace VideoCommon
