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
    m_poll_refresh_fns[idx] = std::move(poll_refresh_fn);
    const bool active = current_tick_ptr != nullptr || completed_tick_ptr != nullptr;
    m_queue_active[idx].store(active, std::memory_order_release);
}

void ResourceLifetimeManager::RefreshTimelines() {
    m_refresh_count.fetch_add(1, std::memory_order_relaxed);
    std::array<RefreshFn, kMaxLifetimeQueues> snapshot;
    {
        std::scoped_lock lock{m_binding_mutex};
        snapshot = m_poll_refresh_fns;
    }
    for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
        if (snapshot[i]) {
            const std::uint64_t polled = snapshot[i]();
            if (!m_completed_ptrs[i].load(std::memory_order_acquire)) {
                AtomicMax(m_completed_ticks[i], polled);
            }
        }
    }
}

TimelinePoint ResourceLifetimeManager::CaptureCurrentPoint() const noexcept {
    TimelinePoint pt;
    for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
        if (!m_queue_active[i].load(std::memory_order_acquire)) {
            continue;
        }
        std::uint64_t tick = 0;
        if (const std::atomic<std::uint64_t>* ptr =
                m_current_ptrs[i].load(std::memory_order_acquire)) {
            tick = ptr->load(std::memory_order_acquire);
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
        std::uint64_t completed = m_completed_ticks[i].load(std::memory_order_acquire);
        if (const std::atomic<std::uint64_t>* ptr =
                m_completed_ptrs[i].load(std::memory_order_acquire)) {
            completed = std::max(completed, ptr->load(std::memory_order_acquire));
        }
        pt.ticks[i] = completed;
    }
    return pt;
}

bool ResourceLifetimeManager::IsComplete(const TimelinePoint& point) const noexcept {
    for (std::size_t i = 0; i < kMaxLifetimeQueues; ++i) {
        if (point.ticks[i] == 0) {
            continue;
        }
        std::uint64_t completed = m_completed_ticks[i].load(std::memory_order_acquire);
        if (const std::atomic<std::uint64_t>* ptr =
                m_completed_ptrs[i].load(std::memory_order_acquire)) {
            completed = std::max(completed, ptr->load(std::memory_order_acquire));
        }
        if (completed < point.ticks[i]) {
            return false;
        }
    }
    return true;
}

void ResourceLifetimeManager::AccountPendingBytes(std::int64_t delta) noexcept {
    if (delta >= 0) {
        m_pending_bytes.fetch_add(static_cast<std::uint64_t>(delta), std::memory_order_relaxed);
    } else {
        const std::uint64_t sub = static_cast<std::uint64_t>(-delta);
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

LifetimeStats ResourceLifetimeManager::GetStats() const noexcept {
    const std::uint64_t retired = m_retired_count.load(std::memory_order_acquire);
    const std::uint64_t reclaimed = m_reclaimed_count.load(std::memory_order_acquire);
    return LifetimeStats{
        .retired_objects = retired,
        .reclaimed_objects = reclaimed,
        .pending_objects = retired > reclaimed ? retired - reclaimed : 0,
        .pending_bytes = m_pending_bytes.load(std::memory_order_acquire),
        .timeline_refreshes = m_refresh_count.load(std::memory_order_acquire),
    };
}

} // namespace VideoCommon
