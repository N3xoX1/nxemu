// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/coherence/manager.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include "yuzu_common/logging/log.h"
#include "common/range_sets.inc"

namespace VideoCommon::Coherence {
namespace {

// A nonempty half-open range within one 64-bit word.
constexpr std::uint64_t BitRange(std::uint32_t begin, std::uint32_t end) {
    constexpr std::uint64_t all = ~std::uint64_t{0};
    return (all << begin) & (all >> (64 - end));
}

bool EnvFlagEnabled(const char* name) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

bool EnvIrVerifyEnabled() noexcept {
    const char* value = std::getenv("NXEMU_GPU_IR");
    return value != nullptr && std::strcmp(value, "verify") == 0;
}

} // namespace

Manager::Manager(bool enable_verify_tracking)
    : m_gpu_write_history(std::make_unique<GpuWriteHistory<>>()),
      m_compute_writes(std::make_unique<ComputeWriteHistory>()),
      m_gpu_modified_device_pages(std::make_unique<AtomicPageBits<>>()),
      m_query_active_async_pages(std::make_unique<AtomicPageBits<34, 12>>()),
      m_query_protected_result_pages(std::make_unique<AtomicPageBits<34, 12>>()),
      m_query_held_result_pages(std::make_unique<AtomicPageBits<34, 12>>()) {
    if (enable_verify_tracking) {
        m_active_page_bits = std::make_unique<std::atomic<std::uint64_t>[]>(kBitmapWords);
        m_alias_page_bits = std::make_unique<std::atomic<std::uint64_t>[]>(kBitmapWords);
    }
    const bool enable_prune = EnvFlagEnabled("NXEMU_DEP_PRUNE");
    const bool enable_deps =
        EnvIrVerifyEnabled() || EnvFlagEnabled("NXEMU_DEP_VERIFY") || enable_prune;
    if (enable_deps) {
        m_dependencies = std::make_unique<PhysicalDependencyTracker>();
        m_dependencies->SetEnabled(true);
        if (EnvFlagEnabled("NXEMU_DEP_ORACLE")) {
            std::size_t window = 128;
            if (const char* env = std::getenv("NXEMU_DEP_ORACLE")) {
                const unsigned long long parsed = std::strtoull(env, nullptr, 10);
                if (parsed >= 16 && parsed <= 4096) {
                    window = static_cast<std::size_t>(parsed);
                }
            }
            m_dependencies->SetOracleEnabled(true, window);
        }
        if (enable_prune) {
            m_dependencies->SetPruneOnComplete(true);
        }
        SetActiveDependencyTracker(m_dependencies.get());
    }
    InstallBufferRangePageCallback();
}

Manager::~Manager() {
    if (m_dependencies) {
        ClearActiveDependencyTracker(m_dependencies.get());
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
    std::deque<Common::RangeSet<std::uint64_t>>::iterator it = m_buffer_committed_gpu_ranges.begin();
    while (it != m_buffer_committed_gpu_ranges.end()) {
        Common::RangeSet<std::uint64_t>& current_intervals = *it;
        std::deque<Common::RangeSet<std::uint64_t>>::iterator next_it = std::next(it);
        while (next_it != m_buffer_committed_gpu_ranges.end()) {
            next_it->ForEach([&current_intervals](std::uint64_t start, std::uint64_t end) {
                current_intervals.Subtract(start, end - start);
            });
            ++next_it;
        }
        ++it;
    }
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
    if (!m_active_page_bits) {
        return false;
    }
    if (page < kTrackedPages) {
        const std::size_t word = static_cast<std::size_t>(page / 64);
        const std::uint64_t bit = std::uint64_t{1} << (page % 64);
        return (m_active_page_bits[word].load(std::memory_order_acquire) & bit) != 0;
    }
    return m_high_active_pages.load(std::memory_order_acquire) != 0;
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
    if (!m_alias_page_bits || m_aliased_page_count.load(std::memory_order_acquire) == 0) {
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

std::uint64_t Manager::OnMappingChanged() {
    m_mapping_changes.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t gen = m_mapping_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (DependenciesEnabled()) [[unlikely]] {
        m_dependencies->RecordMappingChange(gen);
    }
    return gen;
}

void Manager::OnAliasMapped(std::uint64_t physical_page) {
    if (!m_alias_page_bits) {
        return;
    }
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
    if (!m_alias_page_bits) {
        return;
    }
    Shard& shard = m_shards[ShardIndex(physical_page)];
    std::scoped_lock lock{shard.mutex};
    const std::unordered_map<std::uint64_t, std::uint32_t>::iterator it =
        shard.alias_counts.find(physical_page);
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

void Manager::PageState::Update(std::uint32_t begin, std::uint32_t end, bool written) {
    const std::uint32_t first = begin / 64;
    const std::uint32_t last = (end - 1) / 64;
    const std::uint64_t touched = BitRange(first, last + 1);
    if (!written && !(blocks & touched)) {
        return;
    }
    if (!bytes) {
        if ((begin | end) % 64 == 0) {
            blocks = written ? blocks | touched : blocks & ~touched;
            return;
        }
        bytes = std::make_unique_for_overwrite<ByteMask>();
        for (size_t i = 0; i < bytes->size(); ++i) {
            (*bytes)[i] = (blocks >> i) & 1 ? ~std::uint64_t{0} : 0;
        }
    }
    for (std::uint32_t i = first; i <= last; ++i) {
        std::uint64_t& word = (*bytes)[i];
        const std::uint64_t mask =
            BitRange(i == first ? begin % 64 : 0, i == last ? (end - 1) % 64 + 1 : 64);
        word = written ? word | mask : word & ~mask;
        const std::uint64_t bit = std::uint64_t{1} << i;
        blocks = word ? blocks | bit : blocks & ~bit;
    }
}

bool Manager::PageState::Overlaps(std::uint32_t begin, std::uint32_t end) const {
    const std::uint32_t first = begin / 64;
    const std::uint32_t last = (end - 1) / 64;
    std::uint64_t hits = blocks & BitRange(first, last + 1);
    if (!bytes || !hits) {
        return hits != 0;
    }
    if (first == last) {
        return ((*bytes)[first] & BitRange(begin % 64, (end - 1) % 64 + 1)) != 0;
    }
    hits &= ~(std::uint64_t{1} << first | std::uint64_t{1} << last);
    return hits || ((*bytes)[first] & BitRange(begin % 64, 64)) ||
           ((*bytes)[last] & BitRange(0, (end - 1) % 64 + 1));
}

void Manager::SetPageBytes(Shard& shard, std::uint64_t page, std::uint32_t begin,
                           std::uint32_t end) {
    auto [ps, inserted] = shard.pages.FindOrInsert(page);
    if (inserted) {
        SetActivePageBit(page);
        m_active_gpu_pages.fetch_add(1, std::memory_order_release);
    }
    ps->Update(begin, end, true);
}

void Manager::ClearPageBytes(Shard& shard, std::uint64_t page, std::uint32_t begin,
                             std::uint32_t end) {
    PageState* ps = shard.pages.Find(page);
    if (ps == nullptr) {
        return;
    }
    ps->Update(begin, end, false);
    if (ps->blocks == 0) {
        shard.pages.Erase(page);
        ClearActivePageBit(page);
        m_active_gpu_pages.fetch_sub(1, std::memory_order_release);
    }
}

void Manager::RecordPieces(RangeEvent event, std::span<const PhysPiece> pieces) {
    if (pieces.empty()) {
        return;
    }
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
        {
            const std::uint64_t gen =
                m_mapping_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (DependenciesEnabled()) [[unlikely]] {
                m_dependencies->RecordMappingChange(gen);
            }
        }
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
            SetPageBytes(shard, piece.page, piece.begin, piece.end);
            break;
        }
        case RangeEvent::QueryReportWrite: {
            Shard& shard = m_shards[ShardIndex(piece.page)];
            std::scoped_lock lock{shard.mutex};
            SetPageBytes(shard, piece.page, piece.begin, piece.end);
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
                    ClearPageBytes(shard, piece.page, piece.begin, piece.end);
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
                ClearPageBytes(shard, piece.page, piece.begin, piece.end);
            }
            break;
        }
    }
}

Manager::CpuWriteCheck Manager::EvaluateCpuWritePieces(std::span<const PhysPiece> pieces,
                                                       bool legacy_tracker_gpu_modified,
                                                       bool legacy_keeps_gpu_data,
                                                       bool verify_mode) {
    CpuWriteCheck out{};
    m_cpu_writes.fetch_add(1, std::memory_order_relaxed);

    for (const PhysPiece& piece : pieces) {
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
        if (!out.has_exact_gpu_data && ps->Overlaps(piece.begin, piece.end)) {
            out.has_exact_gpu_data = true;
        }
        if (!legacy_keeps_gpu_data) {
            ClearPageBytes(shard, piece.page, piece.begin, piece.end);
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
        LOG_INFO(HW_GPU,
                 "Coherence manager ({} frames): gpu_writes={} downloads={} "
                 "cpu_writes={} over_gpu={} conservative_avoided={} verify_missed={} "
                 "alias_inval={} active_pages={}",
                 f, s.gpu_writes, s.guest_downloads, s.cpu_writes, s.cpu_writes_over_gpu,
                 s.conservative_avoided, s.verify_missed, s.alias_invalidations,
                 s.active_gpu_pages);
    }
}

ManagerStats Manager::GetStats() const noexcept {
    return ManagerStats{
        .gpu_writes = m_gpu_writes.load(std::memory_order_relaxed),
        .guest_downloads = m_guest_downloads.load(std::memory_order_relaxed),
        .cpu_writes = m_cpu_writes.load(std::memory_order_relaxed),
        .cpu_writes_over_gpu = m_cpu_writes_over_gpu.load(std::memory_order_relaxed),
        .conservative_avoided = m_conservative_avoided.load(std::memory_order_relaxed),
        .verify_missed = m_verify_missed.load(std::memory_order_relaxed),
        .alias_invalidations = m_alias_invalidations.load(std::memory_order_relaxed),
        .mapping_changes = m_mapping_changes.load(std::memory_order_relaxed),
        .active_gpu_pages = m_active_gpu_pages.load(std::memory_order_acquire),
    };
}

} // namespace VideoCommon::Coherence
