// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/coherence/manager.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include "yuzu_common/logging/log.h"
#include "yuzu_common/range_sets.inc"

namespace VideoCommon::Coherence {
namespace {

constexpr std::uint32_t kGranuleSize = 1u << Manager::kGranuleBits;

/// Granules touched by [begin, end): conservative outer cover (what a write may have changed).
std::pair<std::uint32_t, std::uint32_t> OuterGranules(std::uint32_t begin, std::uint32_t end) {
    return {begin >> Manager::kGranuleBits, ((end - 1) >> Manager::kGranuleBits) + 1};
}

/// Granules completely covered by [begin, end): inner cover (what a write surely replaced, I7).
std::pair<std::uint32_t, std::uint32_t> InnerGranules(std::uint32_t begin, std::uint32_t end) {
    return {(begin + kGranuleSize - 1) >> Manager::kGranuleBits, end >> Manager::kGranuleBits};
}

template <typename Func>
void ForGranuleWords(std::pair<std::uint32_t, std::uint32_t> range, Func&& func) {
    for (std::uint32_t g = range.first; g < range.second;) {
        const std::uint32_t word = g / 64;
        const std::uint32_t bit = g % 64;
        const std::uint32_t count = std::min<std::uint32_t>(64 - bit, range.second - g);
        const std::uint64_t bits =
            count == 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1) << bit;
        func(word, bits);
        g += count;
    }
}

template <typename Mask>
bool IsMaskEmpty(const Mask& mask) noexcept {
    for (const std::uint64_t w : mask) {
        if (w != 0) {
            return false;
        }
    }
    return true;
}

template <typename Mask>
bool MaskHasOverlap(const Mask& mask, std::uint32_t begin, std::uint32_t end) noexcept {
    bool found = false;
    ForGranuleWords(OuterGranules(begin, end), [&](std::uint32_t word, std::uint64_t bits) {
        found |= (mask[word] & bits) != 0;
    });
    return found;
}

bool RangesOverlap(PhysRange a, PhysRange b) noexcept {
    if (a.size == 0 || b.size == 0) {
        return false;
    }
    const std::uint64_t a_end = a.address + a.size;
    const std::uint64_t b_end = b.address + b.size;
    return a.address < b_end && b.address < a_end;
}

template <typename Func>
void ForEachPhysPagePiece(PhysRange range, Func&& func) {
    if (range.size == 0) {
        return;
    }
    std::uint64_t cursor = range.address;
    const std::uint64_t end = range.address + range.size;
    while (cursor < end) {
        const std::uint64_t page_end = (cursor | (Manager::kPageSize - 1)) + 1;
        const std::uint64_t piece_end = page_end < end ? page_end : end;
        const std::uint64_t page = cursor >> Manager::kPageBits;
        const auto begin = static_cast<std::uint32_t>(cursor & (Manager::kPageSize - 1));
        const auto p_end =
            static_cast<std::uint32_t>(((piece_end - 1) & (Manager::kPageSize - 1)) + 1);
        func(page, begin, p_end);
        cursor = piece_end;
    }
}

} // namespace

Manager::Manager(ResourceLifetimeManager* lifetime)
    : m_lifetime(lifetime),
      m_gpu_write_history(std::make_unique<GpuWriteHistory<>>()),
      m_compute_writes(std::make_unique<ComputeWriteHistory>()),
      m_gpu_modified_device_pages(std::make_unique<AtomicPageBits<>>()),
      m_query_active_async_pages(std::make_unique<AtomicPageBits<34, 12>>()),
      m_query_protected_result_pages(std::make_unique<AtomicPageBits<34, 12>>()),
      m_query_held_result_pages(std::make_unique<AtomicPageBits<34, 12>>()),
      m_active_page_bits(std::make_unique<std::atomic<std::uint64_t>[]>(kBitmapWords)),
      m_alias_page_bits(std::make_unique<std::atomic<std::uint64_t>[]>(kBitmapWords)) {
    InstallBufferRangePageCallback();
    for (std::size_t i = 0; i < kBitmapWords; ++i) {
        m_active_page_bits[i].store(0, std::memory_order_relaxed);
        m_alias_page_bits[i].store(0, std::memory_order_relaxed);
    }
}

void Manager::InstallBufferRangePageCallback() {
    m_buffer_gpu_modified_ranges.SetOnPages(
        [this](std::uint64_t addr, std::uint64_t size, std::int32_t delta) {
            if (delta > 0) {
                m_gpu_modified_device_pages->Set(addr, size);
            } else if (delta < 0 && !m_defer_device_page_clear) {
                m_gpu_modified_device_pages->Clear(addr, size);
            }
            if (m_buffer_on_pages) {
                m_buffer_on_pages(addr, size, delta);
            }
        });
}

void Manager::SyncBufferGpuModifiedDevicePages(std::uint64_t addr, std::uint64_t size) {
    if (size == 0 || addr > std::numeric_limits<std::uint64_t>::max() - size) {
        return;
    }
    const std::uint64_t first_page = Common::AlignDown(addr, kPageSize);
    const std::uint64_t last_end = Common::AlignUp(addr + size, kPageSize);
    if (m_buffer_gpu_modified_ranges.Empty()) {
        m_gpu_modified_device_pages->Clear(first_page, last_end - first_page);
        return;
    }
    std::uint64_t cursor = first_page;
    m_buffer_gpu_modified_ranges.ForEachInRange(
        first_page, last_end - first_page, [&](std::uint64_t start, std::uint64_t end) {
            const std::uint64_t start_page = Common::AlignDown(start, kPageSize);
            if (start_page > cursor) {
                m_gpu_modified_device_pages->Clear(cursor, start_page - cursor);
            }
            cursor = std::max(cursor, Common::AlignUp(end, kPageSize));
        });
    if (cursor < last_end) {
        m_gpu_modified_device_pages->Clear(cursor, last_end - cursor);
    }
}

void Manager::SetBufferGpuModifiedOnPages(BufferModifiedPagesCallback on_pages) {
    m_buffer_on_pages = std::move(on_pages);
}

void Manager::CancelBufferPendingGpuRanges(std::uint64_t addr, std::uint64_t size) {
    if (size == 0) {
        return;
    }
    m_buffer_uncommitted_gpu_ranges.Subtract(addr, size);
    for (Common::RangeSet<std::uint64_t>& interval_set : m_buffer_committed_gpu_ranges) {
        interval_set.Subtract(addr, size);
    }
}

void Manager::AccumulateBufferFlushes() {
    if (m_buffer_uncommitted_gpu_ranges.Empty()) {
        return;
    }
    m_buffer_committed_gpu_ranges.emplace_back(std::move(m_buffer_uncommitted_gpu_ranges));
}

void Manager::CoalesceCommittedBufferFlushes() {
    auto it = m_buffer_committed_gpu_ranges.begin();
    while (it != m_buffer_committed_gpu_ranges.end()) {
        Common::RangeSet<std::uint64_t>& current_intervals = *it;
        auto next_it = std::next(it);
        while (next_it != m_buffer_committed_gpu_ranges.end()) {
            next_it->ForEach([&current_intervals](std::uint64_t start, std::uint64_t end) {
                current_intervals.Subtract(start, end - start);
            });
            ++next_it;
        }
        ++it;
    }
}

ManagerMode Manager::ParseEnvMode() noexcept {
    const char* val = std::getenv("NXEMU_COHERENCE_MANAGER");
    if (val == nullptr || val[0] == '\0') {
#ifdef NXEMU_COHERENCE_OBSERVER
        return ManagerMode::Verify;
#else
        return ManagerMode::Off;
#endif
    }
    if (val[0] == '0') {
        return ManagerMode::Off;
    }
    if (std::strcmp(val, "verify") == 0 || std::strcmp(val, "VERIFY") == 0) {
        return ManagerMode::Verify;
    }
    if (val[0] == '1' || std::strcmp(val, "active") == 0 || std::strcmp(val, "ACTIVE") == 0) {
        return ManagerMode::Active;
    }
    return ManagerMode::Off;
}

void Manager::SetActivePageBit(std::uint64_t page) noexcept {
    if (page < kTrackedPages) {
        const std::size_t word = static_cast<std::size_t>(page / 64);
        const std::uint64_t bit = std::uint64_t{1} << (page % 64);
        m_active_page_bits[word].fetch_or(bit, std::memory_order_release);
    } else {
        m_high_active_pages.fetch_add(1, std::memory_order_release);
    }
}

void Manager::ClearActivePageBit(std::uint64_t page) noexcept {
    if (page < kTrackedPages) {
        const std::size_t word = static_cast<std::size_t>(page / 64);
        const std::uint64_t bit = std::uint64_t{1} << (page % 64);
        m_active_page_bits[word].fetch_and(~bit, std::memory_order_release);
    } else {
        m_high_active_pages.fetch_sub(1, std::memory_order_release);
    }
}

bool Manager::TestActivePage(std::uint64_t page) const noexcept {
    if (page < kTrackedPages) {
        const std::size_t word = static_cast<std::size_t>(page / 64);
        const std::uint64_t bit = std::uint64_t{1} << (page % 64);
        return (m_active_page_bits[word].load(std::memory_order_acquire) & bit) != 0;
    }
    return m_high_active_pages.load(std::memory_order_acquire) != 0;
}

bool Manager::TestActiveRange(PhysRange range) const noexcept {
    if (range.size == 0) {
        return false;
    }
    const std::uint64_t first_page = range.address >> kPageBits;
    const std::uint64_t last_page = (range.address + range.size - 1) >> kPageBits;
    if (last_page >= kTrackedPages) {
        if (m_high_active_pages.load(std::memory_order_acquire) != 0) {
            return true;
        }
        if (first_page >= kTrackedPages) {
            return false;
        }
    }
    const std::uint64_t clamped_last = std::min<std::uint64_t>(last_page, kTrackedPages - 1);
    for (std::uint64_t p = first_page; p <= clamped_last;) {
        const std::size_t word = static_cast<std::size_t>(p / 64);
        const std::uint32_t bit = static_cast<std::uint32_t>(p % 64);
        const std::uint32_t count =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(64 - bit, clamped_last - p + 1));
        const std::uint64_t mask =
            count == 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1) << bit;
        if ((m_active_page_bits[word].load(std::memory_order_acquire) & mask) != 0) {
            return true;
        }
        p += count;
    }
    return false;
}

void Manager::SetAliasPageBit(std::uint64_t page) noexcept {
    if (page < kTrackedPages) {
        const std::size_t word = static_cast<std::size_t>(page / 64);
        const std::uint64_t bit = std::uint64_t{1} << (page % 64);
        m_alias_page_bits[word].fetch_or(bit, std::memory_order_release);
    } else {
        m_high_alias_pages.fetch_add(1, std::memory_order_release);
    }
}

void Manager::ClearAliasPageBit(std::uint64_t page) noexcept {
    if (page < kTrackedPages) {
        const std::size_t word = static_cast<std::size_t>(page / 64);
        const std::uint64_t bit = std::uint64_t{1} << (page % 64);
        m_alias_page_bits[word].fetch_and(~bit, std::memory_order_release);
    } else {
        m_high_alias_pages.fetch_sub(1, std::memory_order_release);
    }
}

bool Manager::IsAliasedPage(std::uint64_t physical_page) const noexcept {
    if (m_aliased_page_count.load(std::memory_order_acquire) == 0) {
        return false;
    }
    if (physical_page < kTrackedPages) {
        const std::size_t word = static_cast<std::size_t>(physical_page / 64);
        const std::uint64_t bit = std::uint64_t{1} << (physical_page % 64);
        return (m_alias_page_bits[word].load(std::memory_order_acquire) & bit) != 0;
    }
    if (m_high_alias_pages.load(std::memory_order_acquire) == 0) {
        return false;
    }
    const Shard& shard = m_shards[ShardIndex(physical_page)];
    std::scoped_lock lock{shard.mutex};
    return shard.alias_counts.contains(physical_page);
}

bool Manager::MayBeGpuWritten(PhysRange range) const noexcept {
    if (range.size == 0) {
        return false;
    }
    if (m_unknown_write_count.load(std::memory_order_acquire) != 0 &&
        HasUnknownWriteOverlapping(range)) {
        return true;
    }
    if (m_active_gpu_pages.load(std::memory_order_acquire) == 0) {
        return false;
    }
    return TestActiveRange(range);
}

bool Manager::HasGpuDataExact(PhysRange range) const {
    if (!MayBeGpuWritten(range)) {
        return false;
    }
    if (m_unknown_write_count.load(std::memory_order_acquire) != 0 &&
        HasUnknownWriteOverlapping(range)) {
        return true;
    }
    bool found = false;
    ForEachPhysPagePiece(range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
        if (found || !TestActivePage(page)) {
            return;
        }
        const Shard& shard = m_shards[ShardIndex(page)];
        std::scoped_lock lock{shard.mutex};
        if (const PageState* ps = shard.pages.Find(page);
            ps != nullptr && MaskHasOverlap(ps->gpu_granules, begin, end)) {
            found = true;
        }
    });
    return found;
}

TimelinePoint Manager::PendingWrites(PhysRange range) const {
    TimelinePoint merged;
    if (range.size == 0) {
        return merged;
    }
    if (m_unknown_write_count.load(std::memory_order_acquire) != 0) {
        merged.Merge(PendingUnknownWrites(range));
    }
    if (m_active_gpu_pages.load(std::memory_order_acquire) == 0 || !TestActiveRange(range)) {
        return merged;
    }
    ForEachPhysPagePiece(range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
        if (!TestActivePage(page)) {
            return;
        }
        const Shard& shard = m_shards[ShardIndex(page)];
        std::scoped_lock lock{shard.mutex};
        if (const PageState* ps = shard.pages.Find(page);
            ps != nullptr && MaskHasOverlap(ps->gpu_granules, begin, end)) {
            merged.Merge(ps->pending_write);
        }
    });
    return merged;
}

VisibilityAction Manager::MakeVisible(PhysRange range, Agent consumer,
                                      const TimelinePoint& completed_now, bool commit_visibility) {
    VisibilityAction action{};
    if (range.size == 0) {
        return action;
    }
    const bool unknown_hit = m_unknown_write_count.load(std::memory_order_acquire) != 0 &&
                             HasUnknownWriteOverlapping(range);
    if (unknown_hit) {
        action.covered_by_unknown_write = true;
        action.wait_point.Merge(PendingUnknownWrites(range));
    }

    bool any_gpu_data = unknown_hit;
    bool any_alias = false;
    ForEachPhysPagePiece(range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
        if (IsAliasedPage(page)) {
            any_alias = true;
        }
        if (!TestActivePage(page)) {
            return;
        }
        const Shard& shard = m_shards[ShardIndex(page)];
        std::scoped_lock lock{shard.mutex};
        if (const PageState* ps = shard.pages.Find(page);
            ps != nullptr && MaskHasOverlap(ps->gpu_granules, begin, end)) {
            any_gpu_data = true;
            action.wait_point.Merge(ps->pending_write);
        }
    });

    if (!any_gpu_data) {
        action.state = RepresentationState::Valid;
        return action;
    }

    const bool pending_on_timeline =
        !action.wait_point.Empty() && !action.wait_point.IsSatisfiedBy(completed_now);

    if (consumer == Agent::GuestCpu || consumer == Agent::HleService ||
        consumer == Agent::Presentation) {
        action.needs_timeline_wait = pending_on_timeline;
        action.needs_guest_download = true;
        action.needs_alias_invalidation = any_alias;
        action.state =
            pending_on_timeline ? RepresentationState::Pending : RepresentationState::Stale;

        if (commit_visibility && !pending_on_timeline) {
            ForEachPhysPagePiece(
                range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
                    if (!TestActivePage(page)) {
                        return;
                    }
                    Shard& shard = m_shards[ShardIndex(page)];
                    std::scoped_lock lock{shard.mutex};
                    ClearPageGranules(shard, page, begin, end);
                });
            if (unknown_hit) {
                ClearUnknownWritesOverlapping(range);
            }
            m_guest_downloads.fetch_add(1, std::memory_order_relaxed);
            action.state = RepresentationState::Valid;
        }
    } else {
        action.needs_gpu_barrier = true;
        action.needs_timeline_wait = pending_on_timeline;
        action.needs_alias_invalidation = any_alias;
        action.state =
            pending_on_timeline ? RepresentationState::Pending : RepresentationState::Valid;
    }
    return action;
}

CoherencyDecision Manager::Declare(Agent writer, const MemoryAccessSet& accesses,
                                   const TimelinePoint& completion) {
    m_declarations.fetch_add(1, std::memory_order_relaxed);
    CoherencyDecision decision{};
    decision.mapping_generation = CurrentMappingGeneration();

    for (const PhysRange& rd : accesses.reads) {
        if (rd.size == 0) {
            continue;
        }
        const TimelinePoint pt = PendingWrites(rd);
        if (!pt.Empty()) {
            decision.needs_gpu_barrier = true;
            decision.wait_point.Merge(pt);
        } else if (HasGpuDataExact(rd)) {
            decision.needs_gpu_barrier = true;
        }
    }

    const TimelinePoint effective_point =
        !completion.Empty() ? completion
                            : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{});

    for (const PhysRange& wr : accesses.writes) {
        if (wr.size == 0) {
            continue;
        }
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        ForEachPhysPagePiece(wr, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
            if (IsAliasedPage(page)) {
                decision.needs_alias_invalidation = true;
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
            Shard& shard = m_shards[ShardIndex(page)];
            std::scoped_lock lock{shard.mutex};
            SetPageGranules(shard, page, begin, end, writer, effective_point);
        });
    }

    for (const PhysRange& uw : accesses.unknown_writes) {
        if (uw.size == 0) {
            continue;
        }
        decision.has_unknown_write = true;
        RecordUnknownWrite(uw, effective_point);
    }

    return decision;
}

void Manager::OnAgentWrite(PhysRange range, Agent writer, const TimelinePoint& completion) {
    if (range.size == 0) {
        return;
    }
    switch (writer) {
    case Agent::Gpu:
    case Agent::QueryUnit:
    case Agent::NvnHle: {
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        const TimelinePoint pt =
            !completion.Empty() ? completion
                                : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{});
        ForEachPhysPagePiece(range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
            if (IsAliasedPage(page)) {
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
            Shard& shard = m_shards[ShardIndex(page)];
            std::scoped_lock lock{shard.mutex};
            SetPageGranules(shard, page, begin, end, writer, pt);
        });
        break;
    }
    case Agent::GuestCpu:
    case Agent::HleService:
    case Agent::DmaEngine:
    case Agent::InlineToMemory:
        if (m_active_gpu_pages.load(std::memory_order_acquire) == 0) {
            break;
        }
        ForEachPhysPagePiece(range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
            if (!TestActivePage(page)) {
                return;
            }
            Shard& shard = m_shards[ShardIndex(page)];
            std::scoped_lock lock{shard.mutex};
            ClearPageGranules(shard, page, begin, end);
        });
        break;
    case Agent::Presentation:
        break;
    }
}

void Manager::RecordUnknownWrite(PhysRange bound, const TimelinePoint& completion) {
    if (bound.size == 0) {
        return;
    }
    m_unknown_write_events.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{m_unknown_mutex};
    for (UnknownBound& existing : m_unknown_writes) {
        if (RangesOverlap(existing.range, bound)) {
            const std::uint64_t new_start = std::min(existing.range.address, bound.address);
            const std::uint64_t new_end =
                std::max(existing.range.address + existing.range.size, bound.address + bound.size);
            existing.range = PhysRange{new_start, new_end - new_start};
            existing.completion.Merge(completion);
            return;
        }
    }
    m_unknown_writes.push_back(UnknownBound{bound, completion});
    m_unknown_write_count.store(static_cast<std::uint32_t>(m_unknown_writes.size()),
                                std::memory_order_release);
}

void Manager::ClearUnknownWritesOverlapping(PhysRange range) {
    if (range.size == 0 || m_unknown_write_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::scoped_lock lock{m_unknown_mutex};
    const std::uint64_t clr_start = range.address;
    const std::uint64_t clr_end = range.address + range.size;
    std::vector<UnknownBound> remaining;
    remaining.reserve(m_unknown_writes.size());
    for (const UnknownBound& b : m_unknown_writes) {
        const std::uint64_t b_start = b.range.address;
        const std::uint64_t b_end = b.range.address + b.range.size;
        if (clr_end <= b_start || clr_start >= b_end) {
            remaining.push_back(b);
            continue;
        }
        if (clr_start > b_start) {
            remaining.push_back(UnknownBound{PhysRange{b_start, clr_start - b_start}, b.completion});
        }
        if (clr_end < b_end) {
            remaining.push_back(UnknownBound{PhysRange{clr_end, b_end - clr_end}, b.completion});
        }
    }
    m_unknown_writes.swap(remaining);
    m_unknown_write_count.store(static_cast<std::uint32_t>(m_unknown_writes.size()),
                                std::memory_order_release);
}

MappingGeneration Manager::OnMappingChanged(PhysRange /*range*/) {
    m_mapping_changes.fetch_add(1, std::memory_order_relaxed);
    return m_mapping_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void Manager::OnAliasMapped(std::uint64_t physical_page) {
    Shard& shard = m_shards[ShardIndex(physical_page)];
    std::scoped_lock lock{shard.mutex};
    const auto [it, inserted] = shard.alias_counts.try_emplace(physical_page, 1u);
    if (!inserted) {
        ++it->second;
    } else {
        SetAliasPageBit(physical_page);
        m_aliased_page_count.fetch_add(1, std::memory_order_release);
    }
    m_mapping_generation.fetch_add(1, std::memory_order_acq_rel);
}

void Manager::OnAliasReleased(std::uint64_t physical_page) {
    Shard& shard = m_shards[ShardIndex(physical_page)];
    std::scoped_lock lock{shard.mutex};
    const auto it = shard.alias_counts.find(physical_page);
    if (it != shard.alias_counts.end()) {
        if (it->second <= 1) {
            shard.alias_counts.erase(it);
            ClearAliasPageBit(physical_page);
            m_aliased_page_count.fetch_sub(1, std::memory_order_release);
        } else {
            --it->second;
        }
    }
    m_mapping_generation.fetch_add(1, std::memory_order_acq_rel);
}

void Manager::SetPageGranules(Shard& shard, std::uint64_t page, std::uint32_t begin,
                              std::uint32_t end, Agent writer, const TimelinePoint& completion) {
    auto [ps, inserted] = shard.pages.FindOrInsert(page);
    if (inserted) {
        SetActivePageBit(page);
        m_active_gpu_pages.fetch_add(1, std::memory_order_release);
    }
    ForGranuleWords(OuterGranules(begin, end), [&](std::uint32_t word, std::uint64_t bits) {
        ps->gpu_granules[word] |= bits;
    });
    ps->pending_write.Merge(completion);
    ps->write_state = completion.Empty() ? WriteState::Declared : WriteState::Submitted;
    ps->last_writer = writer;
}

void Manager::ClearPageGranules(Shard& shard, std::uint64_t page, std::uint32_t begin,
                                std::uint32_t end) {
    PageState* ps = shard.pages.Find(page);
    if (ps == nullptr) {
        return;
    }
    ForGranuleWords(InnerGranules(begin, end), [&](std::uint32_t word, std::uint64_t bits) {
        ps->gpu_granules[word] &= ~bits;
    });
    if (IsMaskEmpty(ps->gpu_granules)) {
        shard.pages.Erase(page);
        ClearActivePageBit(page);
        m_active_gpu_pages.fetch_sub(1, std::memory_order_release);
    }
}

void Manager::RecordSinglePiece(RangeEvent event, const PhysPiece& piece,
                                const TimelinePoint& completion) {
    switch (event) {
    case RangeEvent::BufferGpuWrite: {
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        const TimelinePoint effective =
            !completion.Empty() ? completion
                                : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{});
        if (IsAliasedPage(piece.page)) {
            m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
        }
        Shard& shard = m_shards[ShardIndex(piece.page)];
        std::scoped_lock lock{shard.mutex};
        SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::Gpu, effective);
        return;
    }
    case RangeEvent::QueryReportWrite: {
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        const TimelinePoint effective =
            !completion.Empty() ? completion
                                : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{});
        Shard& shard = m_shards[ShardIndex(piece.page)];
        std::scoped_lock lock{shard.mutex};
        SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::QueryUnit, effective);
        return;
    }
    case RangeEvent::ImageGpuWrite:
        if (IsAliasedPage(piece.page)) {
            m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    case RangeEvent::Unmap:
        m_mapping_changes.fetch_add(1, std::memory_order_relaxed);
        m_mapping_generation.fetch_add(1, std::memory_order_acq_rel);
        if (!TestActivePage(piece.page) || IsAliasedPage(piece.page)) {
            return;
        }
        {
            Shard& shard = m_shards[ShardIndex(piece.page)];
            std::scoped_lock lock{shard.mutex};
            if (!shard.alias_counts.contains(piece.page)) {
                ClearPageGranules(shard, piece.page, piece.begin, piece.end);
            }
        }
        return;
    case RangeEvent::GuestDownload:
        m_guest_downloads.fetch_add(1, std::memory_order_relaxed);
        [[fallthrough]];
    case RangeEvent::EngineWrite:
    case RangeEvent::InlineWrite:
    case RangeEvent::DiscardedGpuWrite:
        if (!TestActivePage(piece.page)) {
            return;
        }
        {
            Shard& shard = m_shards[ShardIndex(piece.page)];
            std::scoped_lock lock{shard.mutex};
            ClearPageGranules(shard, piece.page, piece.begin, piece.end);
        }
        return;
    }
}

void Manager::RecordPieces(RangeEvent event, const std::vector<PhysPiece>& pieces,
                           const TimelinePoint& completion) {
    if (pieces.empty()) {
        return;
    }
    const TimelinePoint effective =
        (event == RangeEvent::BufferGpuWrite || event == RangeEvent::QueryReportWrite)
            ? (!completion.Empty()
                   ? completion
                   : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{}))
            : TimelinePoint{};

    switch (event) {
    case RangeEvent::BufferGpuWrite:
    case RangeEvent::QueryReportWrite:
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        break;
    case RangeEvent::GuestDownload:
        m_guest_downloads.fetch_add(1, std::memory_order_relaxed);
        break;
    case RangeEvent::Unmap:
        m_mapping_changes.fetch_add(1, std::memory_order_relaxed);
        m_mapping_generation.fetch_add(1, std::memory_order_acq_rel);
        break;
    default:
        break;
    }

    for (const PhysPiece& piece : pieces) {
        switch (event) {
        case RangeEvent::BufferGpuWrite: {
            if (IsAliasedPage(piece.page)) {
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
            Shard& shard = m_shards[ShardIndex(piece.page)];
            std::scoped_lock lock{shard.mutex};
            SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::Gpu, effective);
            break;
        }
        case RangeEvent::QueryReportWrite: {
            Shard& shard = m_shards[ShardIndex(piece.page)];
            std::scoped_lock lock{shard.mutex};
            SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::QueryUnit, effective);
            break;
        }
        case RangeEvent::ImageGpuWrite:
            if (IsAliasedPage(piece.page)) {
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        case RangeEvent::Unmap:
            if (TestActivePage(piece.page) && !IsAliasedPage(piece.page)) {
                Shard& shard = m_shards[ShardIndex(piece.page)];
                std::scoped_lock lock{shard.mutex};
                if (!shard.alias_counts.contains(piece.page)) {
                    ClearPageGranules(shard, piece.page, piece.begin, piece.end);
                }
            }
            break;
        case RangeEvent::GuestDownload:
        case RangeEvent::EngineWrite:
        case RangeEvent::InlineWrite:
        case RangeEvent::DiscardedGpuWrite:
            if (TestActivePage(piece.page)) {
                Shard& shard = m_shards[ShardIndex(piece.page)];
                std::scoped_lock lock{shard.mutex};
                ClearPageGranules(shard, piece.page, piece.begin, piece.end);
            }
            break;
        }
    }
}

Manager::CpuWriteCheck Manager::EvaluateSingleCpuWrite(const PhysPiece& piece,
                                                       bool legacy_tracker_gpu_modified,
                                                       bool legacy_keeps_gpu_data,
                                                       bool verify_mode) {
    CpuWriteCheck out{};
    m_cpu_writes.fetch_add(1, std::memory_order_relaxed);

    if (m_unknown_write_count.load(std::memory_order_acquire) != 0) {
        const PhysRange page_range{piece.page << kPageBits, kPageSize};
        if (HasUnknownWriteOverlapping(page_range)) {
            out.has_page_gpu_data = true;
            const PhysRange piece_range{(piece.page << kPageBits) + piece.begin,
                                        piece.end - piece.begin};
            if (HasUnknownWriteOverlapping(piece_range)) {
                out.has_exact_gpu_data = true;
            }
        }
    }

    if (TestActivePage(piece.page)) {
        Shard& shard = m_shards[ShardIndex(piece.page)];
        std::scoped_lock lock{shard.mutex};
        if (PageState* ps = shard.pages.Find(piece.page); ps != nullptr) {
            out.has_page_gpu_data = true;
            if (!out.has_exact_gpu_data &&
                MaskHasOverlap(ps->gpu_granules, piece.begin, piece.end)) {
                out.has_exact_gpu_data = true;
            }
            if (!legacy_keeps_gpu_data) {
                ForGranuleWords(InnerGranules(piece.begin, piece.end),
                                [&](std::uint32_t word, std::uint64_t bits) {
                                    ps->gpu_granules[word] &= ~bits;
                                });
                if (IsMaskEmpty(ps->gpu_granules)) {
                    shard.pages.Erase(piece.page);
                    ClearActivePageBit(piece.page);
                    m_active_gpu_pages.fetch_sub(1, std::memory_order_release);
                }
            }
        }
    }

    if (out.has_exact_gpu_data) {
        m_cpu_writes_over_gpu.fetch_add(1, std::memory_order_relaxed);
        if (verify_mode && !legacy_tracker_gpu_modified && !legacy_keeps_gpu_data) {
            m_verify_missed.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (legacy_tracker_gpu_modified && !out.has_page_gpu_data) {
        out.can_skip_coarse_flush = true;
        m_conservative_avoided.fetch_add(1, std::memory_order_relaxed);
    }
    return out;
}

Manager::CpuWriteCheck Manager::EvaluateCpuWritePieces(const std::vector<PhysPiece>& pieces,
                                                       bool legacy_tracker_gpu_modified,
                                                       bool legacy_keeps_gpu_data,
                                                       bool verify_mode) {
    CpuWriteCheck out{};
    m_cpu_writes.fetch_add(1, std::memory_order_relaxed);

    const bool has_unknown = m_unknown_write_count.load(std::memory_order_acquire) != 0;
    for (const PhysPiece& piece : pieces) {
        if (has_unknown) {
            const PhysRange page_range{piece.page << kPageBits, kPageSize};
            if (HasUnknownWriteOverlapping(page_range)) {
                out.has_page_gpu_data = true;
                const PhysRange piece_range{(piece.page << kPageBits) + piece.begin,
                                            piece.end - piece.begin};
                if (HasUnknownWriteOverlapping(piece_range)) {
                    out.has_exact_gpu_data = true;
                }
            }
        }
        if (!TestActivePage(piece.page)) {
            continue;
        }
        Shard& shard = m_shards[ShardIndex(piece.page)];
        std::scoped_lock lock{shard.mutex};
        PageState* ps = shard.pages.Find(piece.page);
        if (ps == nullptr) {
            continue;
        }
        out.has_page_gpu_data = true;
        if (!out.has_exact_gpu_data &&
            MaskHasOverlap(ps->gpu_granules, piece.begin, piece.end)) {
            out.has_exact_gpu_data = true;
        }
        if (!legacy_keeps_gpu_data) {
            ForGranuleWords(InnerGranules(piece.begin, piece.end),
                            [&](std::uint32_t word, std::uint64_t bits) {
                                ps->gpu_granules[word] &= ~bits;
                            });
            if (IsMaskEmpty(ps->gpu_granules)) {
                shard.pages.Erase(piece.page);
                ClearActivePageBit(piece.page);
                m_active_gpu_pages.fetch_sub(1, std::memory_order_release);
            }
        }
    }

    if (out.has_exact_gpu_data) {
        m_cpu_writes_over_gpu.fetch_add(1, std::memory_order_relaxed);
        if (verify_mode && !legacy_tracker_gpu_modified && !legacy_keeps_gpu_data) {
            m_verify_missed.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (legacy_tracker_gpu_modified && !out.has_page_gpu_data) {
        out.can_skip_coarse_flush = true;
        m_conservative_avoided.fetch_add(1, std::memory_order_relaxed);
    }
    return out;
}

bool Manager::HasUnknownWriteOverlapping(PhysRange range) const {
    std::scoped_lock lock{m_unknown_mutex};
    for (const UnknownBound& b : m_unknown_writes) {
        if (RangesOverlap(b.range, range)) {
            return true;
        }
    }
    return false;
}

TimelinePoint Manager::PendingUnknownWrites(PhysRange range) const {
    TimelinePoint merged;
    std::scoped_lock lock{m_unknown_mutex};
    for (const UnknownBound& b : m_unknown_writes) {
        if (RangesOverlap(b.range, range)) {
            merged.Merge(b.completion);
        }
    }
    return merged;
}

void Manager::ProtectDownloads(ProtectedDomain domain,
                               std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (ranges.empty()) {
        return;
    }
    ProtectedLane& lane = m_protected[static_cast<std::size_t>(domain)];
    std::scoped_lock lk{lane.mutex};
    for (const auto& [addr, size] : ranges) {
        if (size == 0) {
            continue;
        }
        lane.ranges.Add(addr, size);
        lane.pages->Set(addr, size);
    }
}

void Manager::ReleaseProtectedDownloads(
    ProtectedDomain domain, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (ranges.empty()) {
        return;
    }
    ProtectedLane& lane = m_protected[static_cast<std::size_t>(domain)];
    {
        std::scoped_lock lk{lane.mutex};
        constexpr std::uint64_t page_size = AtomicPageBits<34, 12>::PAGE_SIZE;
        for (const auto& [addr, size] : ranges) {
            if (size == 0) {
                continue;
            }
            lane.ranges.Subtract(addr, size);
            // Clear only pages between downloads still in flight so lock-free readers never see a
            // transient clear on a page that remains protected.
            const std::uint64_t end = Common::AlignUp(addr + size, page_size);
            std::uint64_t cursor = Common::AlignDown(addr, page_size);
            lane.ranges.ForEachInRange(cursor, end - cursor,
                                       [&](std::uint64_t begin, std::uint64_t last, std::int32_t) {
                                           const std::uint64_t kept =
                                               Common::AlignDown(begin, page_size);
                                           if (kept > cursor) {
                                               lane.pages->Clear(cursor, kept - cursor);
                                           }
                                           cursor = std::max(cursor, Common::AlignUp(last, page_size));
                                       });
            if (cursor < end) {
                lane.pages->Clear(cursor, end - cursor);
            }
        }
    }
    lane.epoch.fetch_add(1, std::memory_order_release);
    lane.epoch.notify_all();
}

bool Manager::AwaitsProtectedDownload(ProtectedDomain domain, std::uint64_t device_addr,
                                      std::uint64_t size) const noexcept {
    const ProtectedLane& lane = m_protected[static_cast<std::size_t>(domain)];
    return lane.pages->Any(device_addr, size);
}

void Manager::WaitProtectedDownload(ProtectedDomain domain, std::uint64_t device_addr,
                                    std::uint64_t size) const noexcept {
    const ProtectedLane& lane = m_protected[static_cast<std::size_t>(domain)];
    while (lane.pages->Any(device_addr, size)) {
        const std::uint64_t epoch = lane.epoch.load(std::memory_order_acquire);
        bool hit = false;
        {
            std::scoped_lock lk{lane.mutex};
            lane.ranges.ForEachInRange(device_addr, size,
                                       [&](std::uint64_t, std::uint64_t, std::int32_t) {
                                           hit = true;
                                       });
        }
        if (!hit) {
            return;
        }
        lane.epoch.wait(epoch, std::memory_order_acquire);
    }
}

bool Manager::IsRangeProtected(ProtectedDomain domain, std::uint64_t start,
                               std::uint64_t end) const {
    if (end <= start) {
        return true;
    }
    const ProtectedLane& lane = m_protected[static_cast<std::size_t>(domain)];
    std::scoped_lock lk{lane.mutex};
    std::uint64_t cursor = start;
    lane.ranges.ForEachInRange(start, end - start,
                               [&](std::uint64_t begin, std::uint64_t last, std::int32_t) {
                                   if (begin > cursor) {
                                       cursor = 0; // force failure
                                   } else {
                                       cursor = std::max(cursor, last);
                                   }
                               });
    return cursor >= end;
}

void Manager::OnFrame(std::uint64_t report_interval) {
    const std::uint64_t f = m_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    if (report_interval != 0 && (f % report_interval) == 0) {
        const ManagerStats s = GetStats();
        const std::string text = fmt::format(
            "Coherence manager ({} frames): gpu_writes={} unknown={} downloads={} "
            "cpu_writes={} over_gpu={} conservative_avoided={} verify_missed={} "
            "alias_inval={} active_pages={}\n",
            f, s.gpu_writes, s.unknown_writes, s.guest_downloads, s.cpu_writes,
            s.cpu_writes_over_gpu, s.conservative_avoided, s.verify_missed, s.alias_invalidations,
            s.active_gpu_pages);
        LOG_INFO(HW_GPU, "{}", text);
        if (const char* path = std::getenv("NXEMU_COHERENCE_REPORT");
            path != nullptr && path[0] != '\0') {
            if (std::FILE* file = std::fopen(path, "wb")) {
                std::fwrite(text.data(), 1, text.size(), file);
                std::fclose(file);
            }
        }
    }
}

ManagerStats Manager::GetStats() const noexcept {
    return ManagerStats{
        .gpu_writes = m_gpu_writes.load(std::memory_order_relaxed),
        .unknown_writes = m_unknown_write_events.load(std::memory_order_relaxed),
        .guest_downloads = m_guest_downloads.load(std::memory_order_relaxed),
        .cpu_writes = m_cpu_writes.load(std::memory_order_relaxed),
        .cpu_writes_over_gpu = m_cpu_writes_over_gpu.load(std::memory_order_relaxed),
        .conservative_avoided = m_conservative_avoided.load(std::memory_order_relaxed),
        .verify_missed = m_verify_missed.load(std::memory_order_relaxed),
        .alias_invalidations = m_alias_invalidations.load(std::memory_order_relaxed),
        .mapping_changes = m_mapping_changes.load(std::memory_order_relaxed),
        .declarations = m_declarations.load(std::memory_order_relaxed),
        .active_gpu_pages = m_active_gpu_pages.load(std::memory_order_acquire),
    };
}

void Manager::Reset() {
    for (Shard& shard : m_shards) {
        std::scoped_lock lock{shard.mutex};
        shard.pages.Clear();
        shard.alias_counts.clear();
    }
    m_gpu_write_history = std::make_unique<GpuWriteHistory<>>();
    m_compute_writes = std::make_unique<ComputeWriteHistory>();
    m_gpu_modified_device_pages = std::make_unique<AtomicPageBits<>>();
    m_buffer_gpu_modified_ranges.Clear();
    m_buffer_uncommitted_gpu_ranges.Clear();
    m_buffer_committed_gpu_ranges.clear();
    m_buffer_downloaded_scratch.Clear();
    m_buffer_untracked_gpu_writes.Clear();
    m_query_active_async_pages = std::make_unique<AtomicPageBits<34, 12>>();
    m_query_protected_result_pages = std::make_unique<AtomicPageBits<34, 12>>();
    m_query_held_result_pages = std::make_unique<AtomicPageBits<34, 12>>();
    for (ProtectedLane& lane : m_protected) {
        std::scoped_lock lk{lane.mutex};
        lane.ranges.Clear();
        lane.pages = std::make_unique<AtomicPageBits<34, 12>>();
        lane.epoch.fetch_add(1, std::memory_order_release);
    }
    for (std::size_t i = 0; i < kBitmapWords; ++i) {
        m_active_page_bits[i].store(0, std::memory_order_release);
        m_alias_page_bits[i].store(0, std::memory_order_release);
    }
    m_high_active_pages.store(0, std::memory_order_release);
    m_high_alias_pages.store(0, std::memory_order_release);
    m_aliased_page_count.store(0, std::memory_order_release);
    {
        std::scoped_lock lock{m_unknown_mutex};
        m_unknown_writes.clear();
        m_unknown_write_count.store(0, std::memory_order_release);
    }
    m_active_gpu_pages.store(0, std::memory_order_release);
    m_gpu_writes.store(0, std::memory_order_relaxed);
    m_unknown_write_events.store(0, std::memory_order_relaxed);
    m_guest_downloads.store(0, std::memory_order_relaxed);
    m_cpu_writes.store(0, std::memory_order_relaxed);
    m_cpu_writes_over_gpu.store(0, std::memory_order_relaxed);
    m_conservative_avoided.store(0, std::memory_order_relaxed);
    m_verify_missed.store(0, std::memory_order_relaxed);
    m_alias_invalidations.store(0, std::memory_order_relaxed);
    m_mapping_changes.store(0, std::memory_order_relaxed);
    m_declarations.store(0, std::memory_order_relaxed);
    m_frames.store(0, std::memory_order_relaxed);
}

} // namespace VideoCommon::Coherence
