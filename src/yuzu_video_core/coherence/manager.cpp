// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/coherence/manager.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "yuzu_common/logging/log.h"

namespace VideoCommon::Coherence {
namespace {

constexpr std::uint32_t kGranuleSize = 1u << Manager::kGranuleBits;

/// Granules touched by [begin, end): conservative outer cover (what a write may have changed).
std::pair<std::uint32_t, std::uint32_t> OuterGranules(std::uint32_t begin, std::uint32_t end) {
    return {begin >> Manager::kGranuleBits, ((end - 1) >> Manager::kGranuleBits) + 1};
}

/// Granules completely covered by [begin, end): inner cover (what a write surely replaced, Invariant I7).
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
        const auto p_end = static_cast<std::uint32_t>(((piece_end - 1) & (Manager::kPageSize - 1)) + 1);
        func(page, begin, p_end);
        cursor = piece_end;
    }
}

} // namespace

Manager::Manager(ResourceLifetimeManager* lifetime) noexcept : m_lifetime(lifetime) {}

ManagerMode Manager::ParseEnvMode() noexcept {
    const char* val = std::getenv("NXEMU_COHERENCE_MANAGER");
    if (val == nullptr || val[0] == '\0' || val[0] == '0') {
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

void Manager::MarkSummaryBit(std::uint64_t page) noexcept {
    const std::uint64_t block = page >> (kSummaryShift - kPageBits);
    if (block < kSummaryPages) {
        const std::size_t word = static_cast<std::size_t>(block / 64);
        const std::uint64_t bit = std::uint64_t{1} << (block % 64);
        if ((m_summary_bits[word].load(std::memory_order_relaxed) & bit) == 0) {
            m_summary_bits[word].fetch_or(bit, std::memory_order_release);
        }
    } else {
        m_high_phys_pages.fetch_add(1, std::memory_order_release);
    }
}

bool Manager::TestSummaryPage(std::uint64_t page) const noexcept {
    const std::uint64_t block = page >> (kSummaryShift - kPageBits);
    if (block < kSummaryPages) {
        const std::size_t word = static_cast<std::size_t>(block / 64);
        const std::uint64_t bit = std::uint64_t{1} << (block % 64);
        return (m_summary_bits[word].load(std::memory_order_acquire) & bit) != 0;
    }
    return m_high_phys_pages.load(std::memory_order_acquire) != 0;
}

bool Manager::TestSummaryRange(PhysRange range) const noexcept {
    if (range.size == 0) {
        return false;
    }
    const std::uint64_t first_block = range.address >> kSummaryShift;
    const std::uint64_t last_block = (range.address + range.size - 1) >> kSummaryShift;
    if (last_block >= kSummaryPages) {
        if (m_high_phys_pages.load(std::memory_order_acquire) != 0) {
            return true;
        }
        if (first_block >= kSummaryPages) {
            return false;
        }
    }
    const std::uint64_t clamped_last = std::min<std::uint64_t>(last_block, kSummaryPages - 1);
    for (std::uint64_t b = first_block; b <= clamped_last;) {
        const std::size_t word = static_cast<std::size_t>(b / 64);
        const std::uint32_t bit = static_cast<std::uint32_t>(b % 64);
        const std::uint32_t count =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(64 - bit, clamped_last - b + 1));
        const std::uint64_t mask =
            count == 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1) << bit;
        if ((m_summary_bits[word].load(std::memory_order_acquire) & mask) != 0) {
            return true;
        }
        b += count;
    }
    return false;
}

bool Manager::MayBeGpuWritten(PhysRange range) const noexcept {
    if (range.size == 0) {
        return false;
    }
    if (m_unknown_write_count.load(std::memory_order_acquire) != 0) {
        if (HasUnknownWriteOverlapping(range)) {
            return true;
        }
    }
    if (m_active_gpu_pages.load(std::memory_order_acquire) == 0) {
        return false;
    }
    return TestSummaryRange(range);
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
        if (found) {
            return;
        }
        const Shard& shard = m_shards[ShardIndex(page)];
        std::scoped_lock lock{shard.mutex};
        const auto it = shard.pages.find(page);
        if (it != shard.pages.end() && MaskHasOverlap(it->second.gpu_granules, begin, end)) {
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
    if (m_active_gpu_pages.load(std::memory_order_acquire) == 0 || !TestSummaryRange(range)) {
        return merged;
    }
    ForEachPhysPagePiece(range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
        const Shard& shard = m_shards[ShardIndex(page)];
        std::scoped_lock lock{shard.mutex};
        const auto it = shard.pages.find(page);
        if (it != shard.pages.end() && MaskHasOverlap(it->second.gpu_granules, begin, end)) {
            merged.Merge(it->second.pending_write);
        }
    });
    return merged;
}

VisibilityAction Manager::MakeVisible(PhysRange range, Agent consumer,
                                      const TimelinePoint& completed_now,
                                      bool commit_visibility) {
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
        Shard& shard = m_shards[ShardIndex(page)];
        std::scoped_lock lock{shard.mutex};
        if (shard.alias_counts.contains(page)) {
            any_alias = true;
        }
        const auto it = shard.pages.find(page);
        if (it != shard.pages.end() && MaskHasOverlap(it->second.gpu_granules, begin, end)) {
            any_gpu_data = true;
            action.wait_point.Merge(it->second.pending_write);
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
        action.state = pending_on_timeline ? RepresentationState::Pending : RepresentationState::Stale;

        if (commit_visibility && !pending_on_timeline) {
            // Only clear fully covered granules (Invariant I7: partial downloads never clear siblings).
            ForEachPhysPagePiece(range,
                                 [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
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
        // GPU / DMA / NVN consumer: needs barrier if GPU data exists, and alias invalidation if aliased.
        action.needs_gpu_barrier = true;
        action.needs_timeline_wait = pending_on_timeline;
        action.needs_alias_invalidation = any_alias;
        action.state = pending_on_timeline ? RepresentationState::Pending : RepresentationState::Valid;
    }
    return action;
}

CoherencyDecision Manager::Declare(Agent writer, const MemoryAccessSet& accesses,
                                   const TimelinePoint& completion) {
    m_declarations.fetch_add(1, std::memory_order_relaxed);
    CoherencyDecision decision{};
    decision.mapping_generation = CurrentMappingGeneration();

    // 1. Check declared reads against pending GPU/unknown writes.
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

    // 2. Record declared exact writes and check aliases (Invariant I5).
    const TimelinePoint effective_point =
        !completion.Empty() ? completion
                            : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{});

    for (const PhysRange& wr : accesses.writes) {
        if (wr.size == 0) {
            continue;
        }
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        ForEachPhysPagePiece(wr, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
            Shard& shard = m_shards[ShardIndex(page)];
            std::scoped_lock lock{shard.mutex};
            if (shard.alias_counts.contains(page)) {
                decision.needs_alias_invalidation = true;
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
            SetPageGranules(shard, page, begin, end, writer, effective_point);
        });
    }

    // 3. Record conservative unknown-extent write bounds (contract 5.7).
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
            Shard& shard = m_shards[ShardIndex(page)];
            std::scoped_lock lock{shard.mutex};
            if (shard.alias_counts.contains(page)) {
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
            SetPageGranules(shard, page, begin, end, writer, pt);
        });
        break;
    }
    case Agent::GuestCpu:
    case Agent::HleService:
    case Agent::DmaEngine:
    case Agent::InlineToMemory:
        ForEachPhysPagePiece(range, [&](std::uint64_t page, std::uint32_t begin, std::uint32_t end) {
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
    // Merge into an existing identical or overlapping bound to keep the vector compact.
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
        // Preserve uncovered left/right tails (Invariant I7).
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
        shard.active_aliases.fetch_add(1, std::memory_order_release);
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
            shard.active_aliases.fetch_sub(1, std::memory_order_release);
            m_aliased_page_count.fetch_sub(1, std::memory_order_release);
        } else {
            --it->second;
        }
    }
    m_mapping_generation.fetch_add(1, std::memory_order_acq_rel);
}

bool Manager::IsAliasedPage(std::uint64_t physical_page) const {
    const Shard& shard = m_shards[ShardIndex(physical_page)];
    if (shard.active_aliases.load(std::memory_order_acquire) == 0) {
        return false;
    }
    std::scoped_lock lock{shard.mutex};
    return shard.alias_counts.contains(physical_page);
}

void Manager::SetPageGranules(Shard& shard, std::uint64_t page, std::uint32_t begin,
                              std::uint32_t end, Agent writer, const TimelinePoint& completion) {
    auto [it, inserted] = shard.pages.try_emplace(page);
    if (inserted) {
        shard.active_pages.fetch_add(1, std::memory_order_release);
        m_active_gpu_pages.fetch_add(1, std::memory_order_release);
        MarkSummaryBit(page);
    }
    PageState& ps = it->second;
    ForGranuleWords(OuterGranules(begin, end), [&](std::uint32_t word, std::uint64_t bits) {
        ps.gpu_granules[word] |= bits;
    });
    ps.pending_write.Merge(completion);
    ps.write_state = completion.Empty() ? WriteState::Declared : WriteState::Submitted;
    ps.last_writer = writer;
}

void Manager::ClearPageGranules(Shard& shard, std::uint64_t page, std::uint32_t begin,
                                std::uint32_t end) {
    const auto it = shard.pages.find(page);
    if (it == shard.pages.end()) {
        return;
    }
    ForGranuleWords(InnerGranules(begin, end), [&](std::uint32_t word, std::uint64_t bits) {
        it->second.gpu_granules[word] &= ~bits;
    });
    if (IsMaskEmpty(it->second.gpu_granules)) {
        shard.pages.erase(it);
        shard.active_pages.fetch_sub(1, std::memory_order_release);
        m_active_gpu_pages.fetch_sub(1, std::memory_order_release);
    }
}

void Manager::RecordSinglePiece(RangeEvent event, const PhysPiece& piece,
                                const TimelinePoint& completion) {
    Shard& shard = m_shards[ShardIndex(piece.page)];
    switch (event) {
    case RangeEvent::BufferGpuWrite: {
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        const TimelinePoint effective =
            !completion.Empty() ? completion
                                : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{});
        std::scoped_lock lock{shard.mutex};
        if (shard.active_aliases.load(std::memory_order_relaxed) != 0 &&
            shard.alias_counts.contains(piece.page)) {
            m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
        }
        SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::Gpu, effective);
        return;
    }
    case RangeEvent::QueryReportWrite: {
        m_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        const TimelinePoint effective =
            !completion.Empty() ? completion
                                : (m_lifetime ? m_lifetime->CaptureCurrentPoint() : TimelinePoint{});
        std::scoped_lock lock{shard.mutex};
        SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::QueryUnit, effective);
        return;
    }
    case RangeEvent::ImageGpuWrite:
        if (shard.active_aliases.load(std::memory_order_acquire) != 0) {
            std::scoped_lock lock{shard.mutex};
            if (shard.alias_counts.contains(piece.page)) {
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return;
    case RangeEvent::Unmap:
        m_mapping_changes.fetch_add(1, std::memory_order_relaxed);
        m_mapping_generation.fetch_add(1, std::memory_order_acq_rel);
        if (!TestSummaryPage(piece.page) ||
            shard.active_pages.load(std::memory_order_acquire) == 0) {
            return;
        }
        {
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
        if (!TestSummaryPage(piece.page) ||
            shard.active_pages.load(std::memory_order_acquire) == 0) {
            return;
        }
        {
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
        Shard& shard = m_shards[ShardIndex(piece.page)];
        switch (event) {
        case RangeEvent::BufferGpuWrite: {
            std::scoped_lock lock{shard.mutex};
            if (shard.active_aliases.load(std::memory_order_relaxed) != 0 &&
                shard.alias_counts.contains(piece.page)) {
                m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
            }
            SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::Gpu, effective);
            break;
        }
        case RangeEvent::QueryReportWrite: {
            std::scoped_lock lock{shard.mutex};
            SetPageGranules(shard, piece.page, piece.begin, piece.end, Agent::QueryUnit, effective);
            break;
        }
        case RangeEvent::ImageGpuWrite:
            if (shard.active_aliases.load(std::memory_order_acquire) != 0) {
                std::scoped_lock lock{shard.mutex};
                if (shard.alias_counts.contains(piece.page)) {
                    m_alias_invalidations.fetch_add(1, std::memory_order_relaxed);
                }
            }
            break;
        case RangeEvent::Unmap:
            if (TestSummaryPage(piece.page) &&
                shard.active_pages.load(std::memory_order_acquire) != 0) {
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
            if (TestSummaryPage(piece.page) &&
                shard.active_pages.load(std::memory_order_acquire) != 0) {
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

    // Lock-free fast path: skip shard mutex entirely if this 64 KiB block or shard has no active GPU pages.
    Shard& shard = m_shards[ShardIndex(piece.page)];
    if (!out.has_exact_gpu_data && TestSummaryPage(piece.page) &&
        shard.active_pages.load(std::memory_order_acquire) != 0) {
        std::scoped_lock lock{shard.mutex};
        const auto it = shard.pages.find(piece.page);
        if (it != shard.pages.end()) {
            out.has_page_gpu_data = true;
            if (MaskHasOverlap(it->second.gpu_granules, piece.begin, piece.end)) {
                out.has_exact_gpu_data = true;
            }
            // Single-lock check + clear when legacy does not keep GPU data.
            if (!legacy_keeps_gpu_data) {
                ForGranuleWords(InnerGranules(piece.begin, piece.end),
                                [&](std::uint32_t word, std::uint64_t bits) {
                                    it->second.gpu_granules[word] &= ~bits;
                                });
                if (IsMaskEmpty(it->second.gpu_granules)) {
                    shard.pages.erase(it);
                    shard.active_pages.fetch_sub(1, std::memory_order_release);
                    m_active_gpu_pages.fetch_sub(1, std::memory_order_release);
                }
            }
        }
    } else if (out.has_exact_gpu_data && !legacy_keeps_gpu_data && TestSummaryPage(piece.page) &&
               shard.active_pages.load(std::memory_order_acquire) != 0) {
        std::scoped_lock lock{shard.mutex};
        ClearPageGranules(shard, piece.page, piece.begin, piece.end);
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
        Shard& shard = m_shards[ShardIndex(piece.page)];
        if (!TestSummaryPage(piece.page) ||
            shard.active_pages.load(std::memory_order_acquire) == 0) {
            continue;
        }
        std::scoped_lock lock{shard.mutex};
        const auto it = shard.pages.find(piece.page);
        if (it == shard.pages.end()) {
            continue;
        }
        out.has_page_gpu_data = true;
        if (!out.has_exact_gpu_data &&
            MaskHasOverlap(it->second.gpu_granules, piece.begin, piece.end)) {
            out.has_exact_gpu_data = true;
        }
        if (!legacy_keeps_gpu_data) {
            ForGranuleWords(InnerGranules(piece.begin, piece.end),
                            [&](std::uint32_t word, std::uint64_t bits) {
                                it->second.gpu_granules[word] &= ~bits;
                            });
            if (IsMaskEmpty(it->second.gpu_granules)) {
                shard.pages.erase(it);
                shard.active_pages.fetch_sub(1, std::memory_order_release);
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

void Manager::OnFrame(std::uint64_t report_interval) {
    const std::uint64_t f = m_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    if (report_interval != 0 && (f % report_interval) == 0) {
        const ManagerStats s = GetStats();
        LOG_INFO(HW_GPU,
                 "Coherence manager ({} frames): gpu_writes={} unknown={} downloads={} "
                 "cpu_writes={} over_gpu={} conservative_avoided={} verify_missed={} "
                 "alias_inval={} active_pages={}",
                 f, s.gpu_writes, s.unknown_writes, s.guest_downloads, s.cpu_writes,
                 s.cpu_writes_over_gpu, s.conservative_avoided, s.verify_missed,
                 s.alias_invalidations, s.active_gpu_pages);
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
        shard.pages.clear();
        shard.alias_counts.clear();
        shard.active_pages.store(0, std::memory_order_release);
        shard.active_aliases.store(0, std::memory_order_release);
    }
    for (auto& w : m_summary_bits) {
        w.store(0, std::memory_order_release);
    }
    m_high_phys_pages.store(0, std::memory_order_release);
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
