// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/lifetime/resource_lifetime.h"

#include <algorithm>

namespace VideoCommon {

namespace {

void AtomicMax(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept {
    std::uint64_t prev = target.load(std::memory_order_acquire);
    while (value > prev &&
           !target.compare_exchange_weak(prev, value, std::memory_order_release,
                                         std::memory_order_acquire)) {
    }
}

} // namespace

ResourceLifetimeManager::~ResourceLifetimeManager() {
    DrainAll();
}

void ResourceLifetimeManager::BindQueueAtomics(QueueId queue,
                                               const std::atomic<std::uint64_t>* current_tick_ptr,
                                               const std::atomic<std::uint64_t>* completed_tick_ptr,
                                               RefreshFn poll_refresh_fn) {
    const std::size_t idx = static_cast<std::size_t>(queue);
    if (idx >= kMaxLifetimeQueues) {
        return;
    }
    std::scoped_lock lock{m_binding_mutex};
    m_current_ptrs[idx].store(current_tick_ptr, std::memory_order_release);
    m_completed_ptrs[idx].store(completed_tick_ptr, std::memory_order_release);
    m_bindings[idx] = QueueBinding{
        .current_fn = {},
        .completed_fn = {},
        .poll_refresh_fn = std::move(poll_refresh_fn),
    };
    const bool active = current_tick_ptr != nullptr || completed_tick_ptr != nullptr;
    m_queue_active[idx].store(active, std::memory_order_release);
}

void ResourceLifetimeManager::BindQueue(QueueId queue, CurrentTickFn current_fn,
                                        RefreshFn completed_fn, RefreshFn poll_refresh_fn) {
    const std::size_t idx = static_cast<std::size_t>(queue);
    if (idx >= kMaxLifetimeQueues) {
        return;
    }
    std::scoped_lock lock{m_binding_mutex};
    m_bindings[idx] = QueueBinding{
        .current_fn = std::move(current_fn),
        .completed_fn = std::move(completed_fn),
        .poll_refresh_fn = std::move(poll_refresh_fn),
    };
    const bool active = static_cast<bool>(m_bindings[idx].current_fn) ||
                        static_cast<bool>(m_bindings[idx].completed_fn);
    m_queue_active[idx].store(active, std::memory_order_release);
    if (m_bindings[idx].current_fn) {
        AtomicMax(m_current_ticks[idx], m_bindings[idx].current_fn());
    }
    if (m_bindings[idx].completed_fn) {
        AtomicMax(m_completed_ticks[idx], m_bindings[idx].completed_fn());
    }
}

void ResourceLifetimeManager::UpdateTimeline(QueueId queue, std::uint64_t current_tick,
                                             std::uint64_t completed_tick) noexcept {
    const std::size_t idx = static_cast<std::size_t>(queue);
    if (idx >= kMaxLifetimeQueues) {
        return;
    }
    m_queue_active[idx].store(true, std::memory_order_release);
    AtomicMax(m_current_ticks[idx], current_tick);
    AtomicMax(m_completed_ticks[idx], completed_tick);
}

void ResourceLifetimeManager::AdvanceCompleted(QueueId queue,
                                               std::uint64_t completed_tick) noexcept {
    const std::size_t idx = static_cast<std::size_t>(queue);
    if (idx >= kMaxLifetimeQueues) {
        return;
    }
    m_queue_active[idx].store(true, std::memory_order_release);
    AtomicMax(m_completed_ticks[idx], completed_tick);
}

void ResourceLifetimeManager::SetCurrentTick(QueueId queue, std::uint64_t current_tick) noexcept {
    const std::size_t idx = static_cast<std::size_t>(queue);
    if (idx >= kMaxLifetimeQueues) {
        return;
    }
    m_queue_active[idx].store(true, std::memory_order_release);
    AtomicMax(m_current_ticks[idx], current_tick);
}

void ResourceLifetimeManager::RefreshTimelines() {
    m_refresh_count.fetch_add(1, std::memory_order_relaxed);
    std::array<QueueBinding, kMaxLifetimeQueues> snapshot;
    {
        std::scoped_lock lock{m_binding_mutex};
        snapshot = m_bindings;
    }
    for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
        if (snapshot[i].poll_refresh_fn) {
            const std::uint64_t polled = snapshot[i].poll_refresh_fn();
            if (!m_completed_ptrs[i].load(std::memory_order_acquire)) {
                AtomicMax(m_completed_ticks[i], polled);
            }
        } else if (snapshot[i].completed_fn) {
            AtomicMax(m_completed_ticks[i], snapshot[i].completed_fn());
        }
        if (snapshot[i].current_fn) {
            AtomicMax(m_current_ticks[i], snapshot[i].current_fn());
        }
    }
}

TimelinePoint ResourceLifetimeManager::CaptureCurrentPoint() const noexcept {
    TimelinePoint pt;
    for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
        if (!m_queue_active[i].load(std::memory_order_acquire)) {
            continue;
        }
        std::uint64_t tick = m_current_ticks[i].load(std::memory_order_acquire);
        if (const auto* ptr = m_current_ptrs[i].load(std::memory_order_acquire)) {
            tick = std::max(tick, ptr->load(std::memory_order_acquire));
        }
        pt.ticks[i] = tick;
    }
    return pt;
}

TimelinePoint ResourceLifetimeManager::CaptureCompletedPoint() const noexcept {
    TimelinePoint pt;
    for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
        if (!m_queue_active[i].load(std::memory_order_acquire)) {
            continue;
        }
        std::uint64_t tick = m_completed_ticks[i].load(std::memory_order_acquire);
        if (const auto* ptr = m_completed_ptrs[i].load(std::memory_order_acquire)) {
            tick = std::max(tick, ptr->load(std::memory_order_acquire));
        }
        pt.ticks[i] = tick;
    }
    return pt;
}

bool ResourceLifetimeManager::IsComplete(const TimelinePoint& point,
                                         std::uint64_t required_recorder_epoch) const noexcept {
    if (required_recorder_epoch != 0 && m_active_recorders.load(std::memory_order_acquire) != 0) {
        return false;
    }
    for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
        if (point.ticks[i] == 0) {
            continue;
        }
        std::uint64_t completed = m_completed_ticks[i].load(std::memory_order_acquire);
        if (const auto* ptr = m_completed_ptrs[i].load(std::memory_order_acquire)) {
            completed = std::max(completed, ptr->load(std::memory_order_acquire));
        }
        if (completed < point.ticks[i]) {
            return false;
        }
    }
    return true;
}

void ResourceLifetimeManager::BeginRecordingBatch() noexcept {
    m_active_recorders.fetch_add(1, std::memory_order_acq_rel);
    m_recorder_epoch.fetch_add(1, std::memory_order_release);
}

void ResourceLifetimeManager::EndRecordingBatch() noexcept {
    m_active_recorders.fetch_sub(1, std::memory_order_acq_rel);
}

void ResourceLifetimeManager::Retire(TimelinePoint point, Destroyer destroyer,
                                     std::uint64_t bytes_hint) {
    if (!destroyer) {
        return;
    }
    RetiredEntry entry{
        .point = point,
        .recorder_epoch = m_active_recorders.load(std::memory_order_acquire) != 0
                              ? m_recorder_epoch.load(std::memory_order_acquire)
                              : 0,
        .bytes_hint = bytes_hint,
        .destroyer = std::move(destroyer),
    };
    AccountRetired(1);
    if (bytes_hint != 0) {
        AccountPendingBytes(static_cast<std::int64_t>(bytes_hint));
    }
    std::scoped_lock lock{m_retired_mutex};
    m_retired.push_back(std::move(entry));
}

void ResourceLifetimeManager::RetireCurrent(Destroyer destroyer, std::uint64_t bytes_hint) {
    Retire(CaptureCurrentPoint(), std::move(destroyer), bytes_hint);
}

std::size_t ResourceLifetimeManager::Collect(bool refresh_if_pending) {
    std::vector<Destroyer> ready;
    std::uint64_t freed_bytes = 0;

    auto extract_ready = [&] {
        std::scoped_lock lock{m_retired_mutex};
        auto it = m_retired.begin();
        while (it != m_retired.end()) {
            if (IsComplete(it->point, it->recorder_epoch)) {
                freed_bytes += it->bytes_hint;
                ready.push_back(std::move(it->destroyer));
                it = m_retired.erase(it);
            } else {
                ++it;
            }
        }
        return !m_retired.empty();
    };

    const bool still_pending = extract_ready();
    if (refresh_if_pending && still_pending) {
        RefreshTimelines();
        extract_ready();
    }

    // Run destroyers outside m_retired_mutex so a destructor cannot deadlock if it retires another object.
    for (auto& fn : ready) {
        if (fn) {
            fn();
        }
    }
    if (!ready.empty()) {
        AccountReclaimed(ready.size());
    }
    if (freed_bytes != 0) {
        AccountPendingBytes(-static_cast<std::int64_t>(freed_bytes));
    }
    return ready.size();
}

void ResourceLifetimeManager::DrainAll() {
    std::deque<RetiredEntry> all;
    {
        std::scoped_lock lock{m_retired_mutex};
        all.swap(m_retired);
    }
    std::uint64_t freed_bytes = 0;
    for (auto& entry : all) {
        freed_bytes += entry.bytes_hint;
        if (entry.destroyer) {
            entry.destroyer();
        }
    }
    if (!all.empty()) {
        AccountReclaimed(all.size());
    }
    if (freed_bytes != 0) {
        AccountPendingBytes(-static_cast<std::int64_t>(freed_bytes));
    }
}

void ResourceLifetimeManager::SetMemoryBudget(MemoryBudget budget) noexcept {
    m_soft_limit_bytes.store(budget.soft_limit_bytes, std::memory_order_release);
    m_hard_limit_bytes.store(budget.hard_limit_bytes, std::memory_order_release);
}

MemoryBudget ResourceLifetimeManager::GetMemoryBudget() const noexcept {
    return MemoryBudget{
        .soft_limit_bytes = m_soft_limit_bytes.load(std::memory_order_acquire),
        .hard_limit_bytes = m_hard_limit_bytes.load(std::memory_order_acquire),
    };
}

void ResourceLifetimeManager::SetLiveTrackedBytes(std::uint64_t bytes) noexcept {
    m_live_bytes.store(bytes, std::memory_order_release);
}

void ResourceLifetimeManager::AddLiveTrackedBytes(std::int64_t delta) noexcept {
    if (delta >= 0) {
        m_live_bytes.fetch_add(static_cast<std::uint64_t>(delta), std::memory_order_relaxed);
    } else {
        const auto sub = static_cast<std::uint64_t>(-delta);
        std::uint64_t prev = m_live_bytes.load(std::memory_order_relaxed);
        while (!m_live_bytes.compare_exchange_weak(prev, prev > sub ? prev - sub : 0,
                                                   std::memory_order_relaxed)) {
        }
    }
}

void ResourceLifetimeManager::AccountPendingBytes(std::int64_t delta) noexcept {
    if (delta >= 0) {
        m_pending_bytes.fetch_add(static_cast<std::uint64_t>(delta), std::memory_order_relaxed);
    } else {
        const auto sub = static_cast<std::uint64_t>(-delta);
        std::uint64_t prev = m_pending_bytes.load(std::memory_order_relaxed);
        while (!m_pending_bytes.compare_exchange_weak(prev, prev > sub ? prev - sub : 0,
                                                      std::memory_order_relaxed)) {
        }
    }
}

void ResourceLifetimeManager::AccountRetired(std::uint64_t count) noexcept {
    m_retired_count.fetch_add(count, std::memory_order_relaxed);
}

void ResourceLifetimeManager::AccountReclaimed(std::uint64_t count) noexcept {
    m_reclaimed_count.fetch_add(count, std::memory_order_relaxed);
}

MemoryPressure ResourceLifetimeManager::EvaluatePressure() const noexcept {
    const std::uint64_t live = m_live_bytes.load(std::memory_order_acquire);
    const std::uint64_t hard = m_hard_limit_bytes.load(std::memory_order_acquire);
    if (hard != 0 && live >= hard) {
        return MemoryPressure::HardLimit;
    }
    const std::uint64_t soft = m_soft_limit_bytes.load(std::memory_order_acquire);
    if (soft != 0 && live >= soft) {
        return MemoryPressure::SoftLimit;
    }
    return MemoryPressure::Normal;
}

LifetimeStats ResourceLifetimeManager::GetStats() const noexcept {
    const std::uint64_t retired = m_retired_count.load(std::memory_order_acquire);
    const std::uint64_t reclaimed = m_reclaimed_count.load(std::memory_order_acquire);
    return LifetimeStats{
        .retired_objects = retired,
        .reclaimed_objects = reclaimed,
        .pending_objects = retired > reclaimed ? retired - reclaimed : 0,
        .pending_bytes = m_pending_bytes.load(std::memory_order_acquire),
        .live_tracked_bytes = m_live_bytes.load(std::memory_order_acquire),
        .active_batch_recorders = m_active_recorders.load(std::memory_order_acquire),
        .timeline_refreshes = m_refresh_count.load(std::memory_order_acquire),
    };
}

} // namespace VideoCommon
