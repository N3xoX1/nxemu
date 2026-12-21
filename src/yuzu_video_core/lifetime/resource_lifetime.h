// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T10 (G1.1): Timeline-native Resource Lifetime Manager.
// Enforces contract invariant I4: no host resource is destroyed or reused before the
// referencing GPU queue submission has completed.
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

/// Host queue classes for timeline tracking.
enum class QueueId : std::uint8_t {
    Graphics = 0,
    Count = 1,
};

inline constexpr std::size_t kMaxLifetimeQueues = static_cast<std::size_t>(QueueId::Count);

/// Queue timeline frontier. A tick of 0 on a queue means no dependency on that queue.
struct TimelinePoint {
    std::array<std::uint64_t, kMaxLifetimeQueues> ticks{};

    constexpr TimelinePoint() = default;

    static constexpr TimelinePoint Single(QueueId queue, std::uint64_t tick) noexcept {
        TimelinePoint pt;
        pt.ticks[static_cast<std::size_t>(queue)] = tick;
        return pt;
    }

    [[nodiscard]] constexpr std::uint64_t Get(QueueId queue) const noexcept {
        return ticks[static_cast<std::size_t>(queue)];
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

struct LifetimeStats {
    std::uint64_t retired_objects = 0;
    std::uint64_t reclaimed_objects = 0;
    std::uint64_t pending_objects = 0;
    std::uint64_t pending_bytes = 0;
    std::uint64_t timeline_refreshes = 0;
};

/// Central timeline & deferred-destruction coordinator (roadmap T10 / G1.1).
///
/// Backends bind the active queue's atomic current/completed tick counters and optional
/// poll hook. Individual caches attach a zero-allocation `TimelineDestructionQueue<T>` to it.
class ResourceLifetimeManager {
public:
    using RefreshFn = std::function<std::uint64_t()>;

    ResourceLifetimeManager() = default;
    ~ResourceLifetimeManager() = default;

    ResourceLifetimeManager(const ResourceLifetimeManager&) = delete;
    ResourceLifetimeManager& operator=(const ResourceLifetimeManager&) = delete;

    /// Binds lock-free external atomic tick counters for a queue (zero-mutex live reads).
    void BindQueueAtomics(QueueId queue, const std::atomic<std::uint64_t>* current_tick_ptr,
                          const std::atomic<std::uint64_t>* completed_tick_ptr,
                          RefreshFn poll_refresh_fn = {});

    /// Refreshes all bound queues via their poll callbacks (e.g. vkGetSemaphoreCounterValue).
    void RefreshTimelines();

    /// Captures the current frontier across all active queues.
    [[nodiscard]] TimelinePoint CaptureCurrentPoint() const noexcept;

    /// Captures the completed frontier across all active queues.
    [[nodiscard]] TimelinePoint CaptureCompletedPoint() const noexcept;

    /// True iff `point` has completed on every referenced queue.
    [[nodiscard]] bool IsComplete(const TimelinePoint& point) const noexcept;

    void AccountPendingBytes(std::int64_t delta) noexcept;
    void AccountRetired(std::uint64_t count = 1) noexcept;
    void AccountReclaimed(std::uint64_t count = 1) noexcept;
    [[nodiscard]] LifetimeStats GetStats() const noexcept;

private:
    std::array<std::atomic<std::uint64_t>, kMaxLifetimeQueues> m_completed_ticks{};
    std::array<std::atomic<const std::atomic<std::uint64_t>*>, kMaxLifetimeQueues> m_current_ptrs{};
    std::array<std::atomic<const std::atomic<std::uint64_t>*>, kMaxLifetimeQueues>
        m_completed_ptrs{};
    std::array<std::atomic<bool>, kMaxLifetimeQueues> m_queue_active{};

    mutable std::mutex m_binding_mutex;
    std::array<RefreshFn, kMaxLifetimeQueues> m_poll_refresh_fns{};

    std::atomic<std::uint64_t> m_pending_bytes{0};
    std::atomic<std::uint64_t> m_retired_count{0};
    std::atomic<std::uint64_t> m_reclaimed_count{0};
    std::atomic<std::uint64_t> m_refresh_count{0};
};

/// Typed deferred-destruction queue backed by `ResourceLifetimeManager`.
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
        if (!m_manager) {
            m_fallback_rings[m_fallback_index].push_back(std::move(object));
            return;
        }
        const TimelinePoint point = m_manager->CaptureCurrentPoint();
        m_timeline_entries.push_back(Entry{point, bytes_hint, std::move(object)});
        m_manager->AccountRetired();
        if (bytes_hint != 0) {
            m_manager->AccountPendingBytes(static_cast<std::int64_t>(bytes_hint));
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
        for (std::vector<T>& bucket : m_fallback_rings) {
            bucket.clear();
        }
    }

    [[nodiscard]] std::size_t PendingCount() const noexcept {
        if (m_manager) {
            return m_timeline_entries.size();
        }
        std::size_t total = 0;
        for (const std::vector<T>& bucket : m_fallback_rings) {
            total += bucket.size();
        }
        return total;
    }

private:
    struct Entry {
        TimelinePoint point;
        std::uint64_t bytes_hint = 0;
        T object;
    };

    std::size_t ReclaimReady() {
        std::size_t freed = 0;
        std::uint64_t freed_bytes = 0;
        // Entries are pushed with monotonic submission ticks, so completed entries pop from front.
        while (!m_timeline_entries.empty()) {
            const Entry& front = m_timeline_entries.front();
            if (!m_manager->IsComplete(front.point)) {
                break;
            }
            freed_bytes += front.bytes_hint;
            m_timeline_entries.pop_front();
            ++freed;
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

/// Explicit lifecycle states for asynchronous GPU work & readbacks (Contract §18).
enum class AsyncWorkState : std::uint8_t {
    Recorded = 0,
    Submitted = 1,
    Completed = 2,
    Cancelled = 3,
    Failed = 4,
    Retired = 5,
};

struct AsyncWorkRecord {
    std::uint64_t id = 0;
    AsyncWorkState state = AsyncWorkState::Recorded;
    std::uint64_t source_version = 0;
    std::uint64_t dst_mapping_gen = 0;
    TimelinePoint submission_point{};
    bool waiters_released = false;
    bool completion_published = false;
    bool storage_released = false;
};

/// Tracks asynchronous work items across Recorded -> Submitted -> Completed/Failed/Cancelled ->
/// Retired transitions so cancellation before submission, submission failure, device loss, and
/// delayed readbacks never publish false completion or retire in-flight storage prematurely.
class AsyncWorkLifecycle {
public:
    [[nodiscard]] std::uint64_t Record(std::uint64_t source_version,
                                       std::uint64_t dst_mapping_gen);
    [[nodiscard]] bool CancelBeforeSubmit(std::uint64_t id);
    [[nodiscard]] bool Submit(std::uint64_t id, const TimelinePoint& point);
    std::vector<std::uint64_t> PollCompletions(const TimelinePoint& completed_point);
    [[nodiscard]] bool FailAfterSubmit(std::uint64_t id);
    std::size_t OnDeviceLoss();
    [[nodiscard]] bool CanCommitReadback(std::uint64_t id, std::uint64_t current_dst_mapping_gen,
                                         bool destination_modified,
                                         std::uint64_t source_version) const noexcept;
    [[nodiscard]] bool Retire(std::uint64_t id);
    [[nodiscard]] const AsyncWorkRecord* Find(std::uint64_t id) const noexcept;

private:
    AsyncWorkRecord* FindMut(std::uint64_t id) noexcept;

    std::uint64_t m_next_id = 1;
    std::vector<AsyncWorkRecord> m_records;
};

} // namespace VideoCommon
