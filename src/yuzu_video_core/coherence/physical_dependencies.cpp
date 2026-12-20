// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/coherence/physical_dependencies.h"

#include <algorithm>
#include <cstdio>

namespace VideoCommon::Coherence {
namespace {

constexpr std::array<const char*, static_cast<std::size_t>(CommandClass::Count)> kClassNames{{
    "draw",
    "draw_indirect",
    "draw_texture",
    "clear",
    "compute",
    "compute_indirect",
    "buffer_copy",
    "buffer_clear",
    "image_copy",
    "image_transfer",
    "blit",
    "inline_upload",
    "query",
    "cpu_write",
    "cpu_readback",
    "barrier",
    "mapping_change",
    "resource_retire",
}};

bool IsTransferClass(CommandClass kind) noexcept {
    switch (kind) {
    case CommandClass::BufferCopy:
    case CommandClass::BufferClear:
    case CommandClass::ImageCopy:
    case CommandClass::ImageTransfer:
    case CommandClass::Blit:
    case CommandClass::InlineUpload:
        return true;
    default:
        return false;
    }
}

bool IsComputeClass(CommandClass kind) noexcept {
    return kind == CommandClass::Compute || kind == CommandClass::ComputeIndirect;
}

/// Subtracts [cut.begin, cut.end) from a list of half-open intervals in place.
void SubtractInterval(std::vector<PhysicalInterval>& list, const PhysicalInterval& cut) {
    if (!cut.Valid() || list.empty()) {
        return;
    }
    std::size_t i = 0;
    while (i < list.size()) {
        PhysicalInterval& cur = list[i];
        if (!cur.Overlaps(cut)) {
            ++i;
            continue;
        }
        if (cut.begin <= cur.begin && cut.end >= cur.end) {
            list[i] = list.back();
            list.pop_back();
            continue;
        }
        if (cut.begin <= cur.begin) {
            cur.begin = cut.end;
            ++i;
        } else if (cut.end >= cur.end) {
            cur.end = cut.begin;
            ++i;
        } else {
            const PhysicalInterval tail{cut.end, cur.end};
            cur.end = cut.begin;
            list.push_back(tail);
            ++i;
        }
    }
}

bool AnyOverlaps(const std::vector<PhysicalInterval>& list, const PhysicalInterval& range) noexcept {
    for (const PhysicalInterval& cur : list) {
        if (cur.Overlaps(range)) {
            return true;
        }
    }
    return false;
}

} // namespace

const char* CommandClassName(CommandClass kind) noexcept {
    const std::size_t idx = static_cast<std::size_t>(kind);
    return idx < kClassNames.size() ? kClassNames[idx] : "unknown";
}

// ---------------------------------------------------------------------------
// OrderedReferenceOracle
// ---------------------------------------------------------------------------

bool OrderedReferenceOracle::AccessesOverlap(const PhysicalAccess& a,
                                             const PhysicalAccess& b) noexcept {
    if (!a.range.Overlaps(b.range)) {
        return false;
    }
    if (a.resource.domain == ResourceDomain::Image && b.resource.domain == ResourceDomain::Image &&
        a.resource.id != 0 && a.resource.id == b.resource.id && a.subresource.HasBounds() &&
        b.subresource.HasBounds()) {
        return a.subresource.Overlaps(b.subresource);
    }
    return true;
}

bool OrderedReferenceOracle::WriteSubsumes(const PhysicalAccess& writer,
                                           const PhysicalAccess& older) noexcept {
    if (writer.resource.domain == ResourceDomain::Image &&
        older.resource.domain == ResourceDomain::Image && writer.resource.id != 0 &&
        writer.resource.id == older.resource.id) {
        return writer.subresource.Covers(older.subresource);
    }
    // A write to a specific subresource of an image does not necessarily overwrite every byte of
    // an arbitrary overlapping physical buffer/image unless it covers the whole image.
    if (writer.resource.domain == ResourceDomain::Image && writer.subresource.HasBounds()) {
        return false;
    }
    return true;
}

CommandHazardSummary OrderedReferenceOracle::EvaluateAndAppend(
    const CommandRecord& cmd, std::span<const RecordedAccess> reads,
    std::span<const RecordedAccess> writes) {
    CommandHazardSummary summary{};
    summary.serial = cmd.serial;

    // Canonical liveness: computes the surviving byte intervals of a prior access `a` (at index
    // `cmd_idx`, `is_read` true if it was a read so same-command writes also subsume it) that were
    // not overwritten by any subsequent subsuming write.
    const auto compute_live_intervals = [&](std::size_t cmd_idx, const RecordedAccess& a,
                                            bool is_read,
                                            std::vector<PhysicalInterval>& out) -> bool {
        out.clear();
        const std::size_t start_k = is_read ? cmd_idx : cmd_idx + 1;
        if (a.unknown) {
            for (std::size_t k = start_k; k < m_commands.size(); ++k) {
                for (const RecordedAccess& lw : m_commands[k].writes) {
                    if (lw.unknown) {
                        return false;
                    }
                }
            }
            return true;
        }
        if (!a.access.range.Valid()) {
            return false;
        }
        out.push_back(a.access.range);
        for (std::size_t k = start_k; k < m_commands.size() && !out.empty(); ++k) {
            for (const RecordedAccess& lw : m_commands[k].writes) {
                if (lw.unknown) {
                    out.clear();
                    return false;
                }
                if (WriteSubsumes(lw.access, a.access)) {
                    SubtractInterval(out, lw.access.range);
                    if (out.empty()) {
                        return false;
                    }
                }
            }
        }
        return !out.empty();
    };

    // For a surviving unknown prior access at `cmd_idx`, checks whether `query` has at least one
    // byte NOT already overwritten by a newer subsuming write.
    const auto unknown_visible_to = [&](std::size_t cmd_idx, bool is_read,
                                        const RecordedAccess& query) -> bool {
        const std::size_t start_k = is_read ? cmd_idx : cmd_idx + 1;
        if (query.unknown) {
            for (std::size_t k = start_k; k < m_commands.size(); ++k) {
                for (const RecordedAccess& lw : m_commands[k].writes) {
                    if (lw.unknown) {
                        return false;
                    }
                }
            }
            return true;
        }
        if (!query.access.range.Valid()) {
            return false;
        }
        std::vector<PhysicalInterval> uncovered;
        uncovered.push_back(query.access.range);
        for (std::size_t k = start_k; k < m_commands.size() && !uncovered.empty(); ++k) {
            for (const RecordedAccess& lw : m_commands[k].writes) {
                if (lw.unknown) {
                    return false;
                }
                if (WriteSubsumes(lw.access, query.access)) {
                    SubtractInterval(uncovered, lw.access.range);
                    if (uncovered.empty()) {
                        return false;
                    }
                }
            }
        }
        return !uncovered.empty();
    };

    std::vector<PhysicalInterval> live;
    live.reserve(8);

    // Pre-check whether any current access could possibly overlap a prior access before
    // running the full interval-subtraction liveness check.
    bool cur_has_unknown_read = false;
    bool cur_has_unknown_write = false;
    for (const RecordedAccess& r : reads) {
        if (r.unknown) {
            cur_has_unknown_read = true;
            break;
        }
    }
    for (const RecordedAccess& w : writes) {
        if (w.unknown) {
            cur_has_unknown_write = true;
            break;
        }
    }
    const auto may_overlap_reads = [&](const RecordedAccess& prev_acc) -> bool {
        if (reads.empty()) {
            return false;
        }
        if (prev_acc.unknown || cur_has_unknown_read) {
            return true;
        }
        for (const RecordedAccess& r : reads) {
            if (AccessesOverlap(prev_acc.access, r.access)) {
                return true;
            }
        }
        return false;
    };
    const auto may_overlap_writes = [&](const RecordedAccess& prev_acc) -> bool {
        if (writes.empty()) {
            return false;
        }
        if (prev_acc.unknown || cur_has_unknown_write) {
            return true;
        }
        for (const RecordedAccess& w : writes) {
            if (AccessesOverlap(prev_acc.access, w.access)) {
                return true;
            }
        }
        return false;
    };

    // Walk newest-to-oldest so the first hit per hazard class immediately yields the exact
    // latest producer serial and allows early termination.
    for (std::size_t j = m_commands.size(); j-- > 0;) {
        const bool need_raw = !reads.empty() && !summary.has_raw;
        const bool need_waw = !writes.empty() && !summary.has_waw;
        const bool need_war = !writes.empty() && !summary.has_war;
        if (!need_raw && !need_waw && !need_war) {
            break;
        }
        const RecordedCommand& prev = m_commands[j];
        // Check prior Writes against current Reads (RAW) and current Writes (WAW).
        if (need_raw || need_waw) {
            for (const RecordedAccess& pw : prev.writes) {
                const bool check_r = need_raw && !summary.has_raw && may_overlap_reads(pw);
                const bool check_w = need_waw && !summary.has_waw && may_overlap_writes(pw);
                if (!check_r && !check_w) {
                    continue;
                }
                if (!compute_live_intervals(j, pw, false, live)) {
                    continue;
                }
                if (check_r) {
                    for (const RecordedAccess& r : reads) {
                        bool hit = false;
                        if (pw.unknown) {
                            hit = unknown_visible_to(j, false, r);
                        } else if (r.unknown) {
                            hit = true;
                        } else if (r.access.range.Valid() && AnyOverlaps(live, r.access.range) &&
                                   AccessesOverlap(pw.access, r.access)) {
                            hit = true;
                        }
                        if (hit) {
                            summary.has_raw = true;
                            summary.latest_raw_producer =
                                std::max(summary.latest_raw_producer, prev.info.serial);
                            break;
                        }
                    }
                }
                if (check_w) {
                    for (const RecordedAccess& w : writes) {
                        bool hit = false;
                        if (pw.unknown) {
                            hit = unknown_visible_to(j, false, w);
                        } else if (w.unknown) {
                            hit = true;
                        } else if (w.access.range.Valid() && AnyOverlaps(live, w.access.range) &&
                                   AccessesOverlap(pw.access, w.access)) {
                            hit = true;
                        }
                        if (hit) {
                            summary.has_waw = true;
                            summary.latest_waw_producer =
                                std::max(summary.latest_waw_producer, prev.info.serial);
                            break;
                        }
                    }
                }
                if ((!need_raw || summary.has_raw) && (!need_waw || summary.has_waw)) {
                    break;
                }
            }
        }
        // Check prior Reads against current Writes (WAR).
        if (need_war) {
            for (const RecordedAccess& pr : prev.reads) {
                if (!may_overlap_writes(pr)) {
                    continue;
                }
                if (!compute_live_intervals(j, pr, true, live)) {
                    continue;
                }
                for (const RecordedAccess& w : writes) {
                    bool hit = false;
                    if (pr.unknown) {
                        hit = unknown_visible_to(j, true, w);
                    } else if (w.unknown) {
                        hit = true;
                    } else if (w.access.range.Valid() && AnyOverlaps(live, w.access.range) &&
                               AccessesOverlap(pr.access, w.access)) {
                        hit = true;
                    }
                    if (hit) {
                        summary.has_war = true;
                        summary.latest_war_producer =
                            std::max(summary.latest_war_producer, prev.info.serial);
                        break;
                    }
                }
                if (summary.has_war) {
                    break;
                }
            }
        }
    }

    // Intra-command RW check.
    for (const RecordedAccess& r : reads) {
        for (const RecordedAccess& w : writes) {
            if (r.unknown || w.unknown || AccessesOverlap(r.access, w.access)) {
                summary.has_intra_rw = true;
                break;
            }
        }
        if (summary.has_intra_rw) {
            break;
        }
    }

    RecordedCommand stored;
    stored.info = cmd;
    stored.reads.assign(reads.begin(), reads.end());
    stored.writes.assign(writes.begin(), writes.end());
    m_commands.push_back(std::move(stored));
    return summary;
}

// ---------------------------------------------------------------------------
// PhysicalDependencyTracker
// ---------------------------------------------------------------------------

void PhysicalDependencyTracker::Reset() {
    std::scoped_lock lock{m_mutex};
    m_next_serial = 0;
    m_pass_counter = 1;
    m_query_epoch = 0;
    m_latest_mapping_gen = 0;
    m_has_active_command = false;
    m_pending_reads.clear();
    m_pending_writes.clear();
    ClearAllLiveEntries();
    m_writers.clear();
    m_last_command_serial = 0;
    m_last_command_class = CommandClass::Draw;
    m_unbarriered_writes = 0;
    m_resource_life.clear();
    m_span_cache.clear();
    m_oracle.Reset();
    if (m_shadow_tracker) {
        m_shadow_tracker->Reset();
    }
    m_stats = {};
}

void PhysicalDependencyTracker::ClearAllLiveEntries() {
    m_entries.clear();
    m_free_entries.clear();
    m_live_entry_count = 0;
    m_write_index.Clear();
    m_read_index.Clear();
    m_live_writer_serials.clear();
    m_live_reader_serials.clear();
    m_unknown_writer.reset();
    m_unknown_reader.reset();
}

std::uint32_t PhysicalDependencyTracker::AllocEntry(const PhysicalAccess& access,
                                                    const CommandRecord& cmd) {
    std::uint32_t id = 0;
    if (!m_free_entries.empty()) {
        id = m_free_entries.back();
        m_free_entries.pop_back();
    } else {
        id = static_cast<std::uint32_t>(m_entries.size());
        m_entries.emplace_back();
    }
    LiveEntry& e = m_entries[id];
    e.access = access;
    e.cmd = cmd;
    e.last_seen_query = 0;
    e.active = true;
    const std::uint64_t sz = access.range.Size();
    if (sz <= kSmallSpanThreshold) {
        e.tier = SpatialTier::Page;
    } else if (sz <= kMediumSpanThreshold) {
        e.tier = SpatialTier::Super;
    } else if (sz <= kLargeSpanThreshold) {
        e.tier = SpatialTier::Mega;
    } else {
        e.tier = SpatialTier::Huge;
    }
    ++m_live_entry_count;
    if (m_live_entry_count > m_stats.peak_live_entries) {
        m_stats.peak_live_entries = m_live_entry_count;
    }
    std::map<std::uint64_t, std::pair<std::uint32_t, CommandRecord>>& serial_map =
        access.intent == AccessIntent::Write ? m_live_writer_serials : m_live_reader_serials;
    std::map<std::uint64_t, std::pair<std::uint32_t, CommandRecord>>::iterator sit =
        serial_map.find(cmd.serial);
    if (sit == serial_map.end()) {
        serial_map.emplace_hint(serial_map.end(), cmd.serial, std::make_pair(1u, cmd));
    } else {
        ++sit->second.first;
    }
    IndexEntry(id);
    return id;
}

void PhysicalDependencyTracker::FreeEntry(std::uint32_t entry_id) {
    LiveEntry& e = m_entries[entry_id];
    if (!e.active) {
        return;
    }
    std::map<std::uint64_t, std::pair<std::uint32_t, CommandRecord>>& serial_map =
        e.access.intent == AccessIntent::Write ? m_live_writer_serials : m_live_reader_serials;
    const std::map<std::uint64_t, std::pair<std::uint32_t, CommandRecord>>::iterator sit =
        serial_map.find(e.cmd.serial);
    if (sit != serial_map.end()) {
        if (sit->second.first <= 1) {
            serial_map.erase(sit);
        } else {
            --sit->second.first;
        }
    }
    UnindexEntry(entry_id);
    e.active = false;
    m_free_entries.push_back(entry_id);
    --m_live_entry_count;
}

void PhysicalDependencyTracker::IndexEntry(std::uint32_t entry_id) {
    const LiveEntry& e = m_entries[entry_id];
    SpatialIndex& idx = IndexForIntent(e.access.intent);
    const auto insert_buckets =
        [&](std::map<std::uint64_t, std::vector<std::uint32_t>>& map, std::uint64_t shift) {
            const std::uint64_t first = e.access.range.begin >> shift;
            const std::uint64_t last = (e.access.range.end - 1) >> shift;
            for (std::uint64_t b = first; b <= last; ++b) {
                map[b].push_back(entry_id);
            }
        };
    switch (e.tier) {
    case SpatialTier::Page: {
        const std::uint64_t first_p = e.access.range.begin >> kPageBits;
        const std::uint64_t last_p = (e.access.range.end - 1) >> kPageBits;
        constexpr std::uint64_t kPagesPerSuperShift = kSuperBits - kPageBits;
        for (std::uint64_t p = first_p; p <= last_p; ++p) {
            PageChunk& chunk = idx.page_chunks[p >> kPagesPerSuperShift];
            std::vector<std::uint32_t>& vec = chunk.pages[p];
            if (vec.empty()) {
                ++idx.page_count;
            }
            vec.push_back(entry_id);
            chunk.summary_dirty = true;
        }
        break;
    }
    case SpatialTier::Super:
        insert_buckets(idx.super_buckets, kSuperBits);
        break;
    case SpatialTier::Mega:
        insert_buckets(idx.mega_buckets, kMegaBits);
        break;
    case SpatialTier::Huge:
        idx.huge_entries.push_back(entry_id);
        break;
    }
}

void PhysicalDependencyTracker::UnindexEntry(std::uint32_t entry_id) {
    const LiveEntry& e = m_entries[entry_id];
    SpatialIndex& idx = IndexForIntent(e.access.intent);
    const auto erase_buckets =
        [&](std::map<std::uint64_t, std::vector<std::uint32_t>>& map, std::uint64_t shift) {
            const std::uint64_t first = e.access.range.begin >> shift;
            const std::uint64_t last = (e.access.range.end - 1) >> shift;
            for (std::uint64_t b = first; b <= last; ++b) {
                const std::map<std::uint64_t, std::vector<std::uint32_t>>::iterator bucket_it =
                    map.find(b);
                if (bucket_it == map.end()) {
                    continue;
                }
                std::vector<std::uint32_t>& vec = bucket_it->second;
                const std::vector<std::uint32_t>::iterator it =
                    std::find(vec.begin(), vec.end(), entry_id);
                if (it != vec.end()) {
                    *it = vec.back();
                    vec.pop_back();
                }
                if (vec.empty()) {
                    map.erase(bucket_it);
                }
            }
        };
    switch (e.tier) {
    case SpatialTier::Page: {
        const std::uint64_t first_p = e.access.range.begin >> kPageBits;
        const std::uint64_t last_p = (e.access.range.end - 1) >> kPageBits;
        constexpr std::uint64_t kPagesPerSuperShift = kSuperBits - kPageBits;
        for (std::uint64_t p = first_p; p <= last_p; ++p) {
            const std::map<std::uint64_t, PageChunk>::iterator chunk_it =
                idx.page_chunks.find(p >> kPagesPerSuperShift);
            if (chunk_it == idx.page_chunks.end()) {
                continue;
            }
            PageChunk& chunk = chunk_it->second;
            const std::map<std::uint64_t, std::vector<std::uint32_t>>::iterator page_it =
                chunk.pages.find(p);
            if (page_it == chunk.pages.end()) {
                continue;
            }
            std::vector<std::uint32_t>& vec = page_it->second;
            const std::vector<std::uint32_t>::iterator it =
                std::find(vec.begin(), vec.end(), entry_id);
            if (it != vec.end()) {
                *it = vec.back();
                vec.pop_back();
            }
            chunk.summary_dirty = true;
            if (vec.empty()) {
                chunk.pages.erase(page_it);
                --idx.page_count;
            }
            if (chunk.pages.empty()) {
                idx.page_chunks.erase(chunk_it);
            }
        }
        break;
    }
    case SpatialTier::Super:
        erase_buckets(idx.super_buckets, kSuperBits);
        break;
    case SpatialTier::Mega:
        erase_buckets(idx.mega_buckets, kMegaBits);
        break;
    case SpatialTier::Huge: {
        const std::vector<std::uint32_t>::iterator it =
            std::find(idx.huge_entries.begin(), idx.huge_entries.end(), entry_id);
        if (it != idx.huge_entries.end()) {
            *it = idx.huge_entries.back();
            idx.huge_entries.pop_back();
        }
        break;
    }
    }
}

void PhysicalDependencyTracker::RefreshPageChunkSummary(PageChunk& chunk) {
    chunk.has_image_entry = false;
    chunk.has_unconsumed = false;
    chunk.has_multiple_resources = false;
    chunk.max_serial = 0;
    chunk.latest_cmd = {};
    chunk.sample_access = {};
    bool have_sample = false;
    for (const auto& [page, bucket] : chunk.pages) {
        (void)page;
        for (const std::uint32_t id : bucket) {
            const LiveEntry& e = m_entries[id];
            if (!e.active) {
                continue;
            }
            if (e.access.resource.domain == ResourceDomain::Image) {
                chunk.has_image_entry = true;
            }
            if (!chunk.has_unconsumed && m_writers.find(e.cmd.serial) != m_writers.end()) {
                chunk.has_unconsumed = true;
            }
            if (e.cmd.serial > chunk.max_serial) {
                chunk.max_serial = e.cmd.serial;
                chunk.latest_cmd = e.cmd;
            }
            if (!have_sample) {
                chunk.sample_access = e.access;
                have_sample = true;
            } else if (!chunk.has_multiple_resources) {
                if (e.access.resource.domain != chunk.sample_access.resource.domain ||
                    e.access.resource.id != chunk.sample_access.resource.id) {
                    chunk.has_multiple_resources = true;
                }
            }
        }
    }
    chunk.summary_dirty = false;
}

void PhysicalDependencyTracker::GatherOverlappingEntries(SpatialIndex& index,
                                                         const PhysicalInterval& range,
                                                         std::vector<std::uint32_t>& out) {
    out.clear();
    if (!range.Valid()) {
        return;
    }
    const std::uint64_t epoch = ++m_query_epoch;
    const auto collect = [&](const std::vector<std::uint32_t>& bucket, bool filter_4k_page) {
        for (const std::uint32_t id : bucket) {
            LiveEntry& e = m_entries[id];
            if (!e.active || e.last_seen_query == epoch) {
                continue;
            }
            if (!filter_4k_page || e.access.range.Shares4KiBPage(range)) {
                e.last_seen_query = epoch;
                out.push_back(id);
            }
        }
    };
    collect(index.huge_entries, true);

    const auto gather_map =
        [&](const std::map<std::uint64_t, std::vector<std::uint32_t>>& map, std::uint64_t shift) {
            if (map.empty()) {
                return;
            }
            const std::uint64_t first = range.begin >> shift;
            const std::uint64_t last = (range.end - 1) >> shift;
            if (first == last) {
                const std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator it =
                    map.find(first);
                if (it != map.end()) {
                    collect(it->second, true);
                }
                return;
            }
            for (std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator it =
                     map.lower_bound(first);
                 it != map.end() && it->first <= last; ++it) {
                collect(it->second, true);
            }
        };
    gather_map(index.super_buckets, kSuperBits);
    gather_map(index.mega_buckets, kMegaBits);

    if (!index.page_chunks.empty()) {
        const std::uint64_t first_chunk = range.begin >> kSuperBits;
        const std::uint64_t last_chunk = (range.end - 1) >> kSuperBits;
        const std::uint64_t first_page = range.begin >> kPageBits;
        const std::uint64_t last_page = (range.end - 1) >> kPageBits;
        for (std::map<std::uint64_t, PageChunk>::const_iterator cit =
                 index.page_chunks.lower_bound(first_chunk);
             cit != index.page_chunks.end() && cit->first <= last_chunk; ++cit) {
            const std::map<std::uint64_t, std::vector<std::uint32_t>>& pages = cit->second.pages;
            if (first_page == last_page) {
                const std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator pit =
                    pages.find(first_page);
                if (pit != pages.end()) {
                    collect(pit->second, false);
                }
            } else {
                for (std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator pit =
                         pages.lower_bound(first_page);
                     pit != pages.end() && pit->first <= last_page; ++pit) {
                    collect(pit->second, false);
                }
            }
        }
    }
}

bool PhysicalDependencyTracker::AccessesOverlap(const PhysicalAccess& a,
                                                const PhysicalAccess& b) noexcept {
    if (!a.range.Overlaps(b.range)) {
        return false;
    }
    if (a.resource.domain == ResourceDomain::Image && b.resource.domain == ResourceDomain::Image &&
        a.resource.id != 0 && a.resource.id == b.resource.id && a.subresource.HasBounds() &&
        b.subresource.HasBounds()) {
        return a.subresource.Overlaps(b.subresource);
    }
    return true;
}

bool PhysicalDependencyTracker::WriteSubsumes(const PhysicalAccess& writer,
                                              const PhysicalAccess& older) noexcept {
    if (writer.resource.domain == ResourceDomain::Image &&
        older.resource.domain == ResourceDomain::Image && writer.resource.id != 0 &&
        writer.resource.id == older.resource.id) {
        return writer.subresource.Covers(older.subresource);
    }
    if (writer.resource.domain == ResourceDomain::Image && writer.subresource.HasBounds()) {
        return false;
    }
    return true;
}

bool PhysicalDependencyTracker::ReadSubsumes(const PhysicalAccess& newer,
                                             const PhysicalAccess& older) noexcept {
    // Only subsume an older read of the exact same resource and SMMU mapping so WAR ordering,
    // alias classification, and future write-subsumption remain 100% invariant.
    if (newer.resource.domain != older.resource.domain || newer.resource.id != older.resource.id) {
        return false;
    }
    if ((newer.resource.device_addr == 0) != (older.resource.device_addr == 0)) {
        return false;
    }
    if (newer.resource.device_addr != 0) {
        const std::uint64_t overlap_phys = std::max(newer.range.begin, older.range.begin);
        const std::uint64_t new_dev =
            newer.resource.device_addr + (overlap_phys - newer.range.begin);
        const std::uint64_t old_dev =
            older.resource.device_addr + (overlap_phys - older.range.begin);
        if (new_dev != old_dev) {
            return false;
        }
    }
    return WriteSubsumes(newer, older);
}

std::uint64_t PhysicalDependencyTracker::ActiveMappingGen() const noexcept {
    std::scoped_lock lock{m_mutex};
    return m_has_active_command ? m_active_command.mapping_gen : 0;
}

std::uint64_t PhysicalDependencyTracker::ActiveGpuMappingGen() const noexcept {
    std::scoped_lock lock{m_mutex};
    return m_has_active_command ? m_active_command.gpu_mapping_gen : 0;
}

bool PhysicalDependencyTracker::IsAliasConflict(const PhysicalAccess& producer,
                                                const PhysicalAccess& consumer) noexcept {
    if (producer.resource.domain != ResourceDomain::Raw &&
        consumer.resource.domain != ResourceDomain::Raw) {
        if (producer.resource.domain != consumer.resource.domain) {
            return true;
        }
        if (producer.resource.id != 0 && consumer.resource.id != 0 &&
            producer.resource.id != consumer.resource.id) {
            return true;
        }
    }
    if (producer.resource.device_addr != 0 && consumer.resource.device_addr != 0) {
        // Compute the SMMU device address corresponding to the overlapping physical start byte.
        const std::uint64_t overlap_phys =
            std::max(producer.range.begin, consumer.range.begin);
        const std::uint64_t prod_dev =
            producer.resource.device_addr + (overlap_phys - producer.range.begin);
        const std::uint64_t cons_dev =
            consumer.resource.device_addr + (overlap_phys - consumer.range.begin);
        if (prod_dev != cons_dev) {
            return true;
        }
    }
    return false;
}

void PhysicalDependencyTracker::RecordFirstConsumer(std::uint64_t producer_serial,
                                                    const CommandRecord& consumer) {
    const std::unordered_map<std::uint64_t, ProducerTrack>::iterator it =
        m_writers.find(producer_serial);
    if (it == m_writers.end() || it->second.consumed) {
        return;
    }
    const ProducerTrack track = it->second;
    m_writers.erase(it);
    ++m_stats.first_consumers_recorded;
    if (IsComputeClass(track.kind)) {
        const std::uint64_t distance =
            consumer.serial > producer_serial ? consumer.serial - producer_serial : 1;
        if (distance <= 1) {
            ++m_stats.compute_immediate_consumer;
        } else {
            ++m_stats.compute_delayed_consumer;
            m_stats.compute_independent_cmds_sum += distance - 1;
        }
        if (consumer.tick == track.tick && consumer.queue == track.queue) {
            ++m_stats.compute_same_submission_consumer;
        } else {
            ++m_stats.compute_cross_submission_consumer;
        }
    }
}

void PhysicalDependencyTracker::TouchResourceUse(const ResourceRef& ref, const CommandRecord& cmd) {
    if (ref.id == 0 || ref.domain == ResourceDomain::Raw) {
        return;
    }
    ResourceLife& life = m_resource_life[ResourceKey{ref.domain, ref.id}];
    if (life.has_retired_version && ref.version <= life.retired_version) {
        ++m_stats.stale_version_accesses;
    }
    const std::size_t q = static_cast<std::size_t>(cmd.queue);
    if (q < kMaxLifetimeQueues && cmd.tick > life.last_use.ticks[q]) {
        life.last_use.ticks[q] = cmd.tick;
    }
}

void PhysicalDependencyTracker::ApplyWriteTrim(std::uint32_t entry_id,
                                               const PhysicalInterval& cut) {
    const LiveEntry& e = m_entries[entry_id];
    if (!e.active || !e.access.range.Overlaps(cut)) {
        return;
    }
    if (cut.begin <= e.access.range.begin && cut.end >= e.access.range.end) {
        FreeEntry(entry_id);
        return;
    }
    // Copy entry data before modifying/allocating since m_entries may reallocate on AllocEntry.
    const PhysicalAccess orig_access = e.access;
    const CommandRecord orig_cmd = e.cmd;
    FreeEntry(entry_id);
    if (cut.begin > orig_access.range.begin) {
        PhysicalAccess left = orig_access;
        left.range.end = cut.begin;
        AllocEntry(left, orig_cmd);
    }
    if (cut.end < orig_access.range.end) {
        PhysicalAccess right = orig_access;
        const std::uint64_t delta = cut.end - orig_access.range.begin;
        right.range.begin = cut.end;
        if (right.resource.device_addr != 0) {
            right.resource.device_addr += delta;
        }
        AllocEntry(right, orig_cmd);
    }
}

bool PhysicalDependencyTracker::BeginCommand(const CommandDescriptor& desc) {
    if (!Enabled()) {
        return false;
    }
    std::scoped_lock lock{m_mutex};
    if (m_has_active_command) {
        return false;
    }
    m_has_active_command = true;
    m_active_command = CommandRecord{
        .serial = ++m_next_serial,
        .kind = desc.kind,
        .tick = desc.tick,
        .queue = desc.queue,
        .pass_id = desc.pass_id != 0 ? desc.pass_id : m_pass_counter,
        .mapping_gen = desc.mapping_gen,
        .gpu_mapping_gen = desc.gpu_mapping_gen,
        .address_space = desc.address_space,
    };
    if (desc.mapping_gen != 0) {
        if (desc.mapping_gen < m_latest_mapping_gen) {
            ++m_stats.stale_mapping_accesses;
        } else {
            m_latest_mapping_gen = desc.mapping_gen;
        }
    }
    m_pending_reads.clear();
    m_pending_writes.clear();
    return true;
}

void PhysicalDependencyTracker::AddPhysicalAccessLocked(const PhysicalAccess& access) {
    if (!m_has_active_command) {
        return;
    }
    if (!access.range.Valid()) {
        AddUnknownAccessLocked(access.intent, access.stage, access.resource);
        return;
    }
    const auto push_unique = [](std::vector<PendingAccess>& list, const PhysicalAccess& acc) {
        for (const PendingAccess& existing : list) {
            if (!existing.unknown && existing.access.range == acc.range &&
                existing.access.resource.domain == acc.resource.domain &&
                existing.access.resource.id == acc.resource.id &&
                existing.access.resource.device_addr == acc.resource.device_addr &&
                existing.access.subresource == acc.subresource) {
                return;
            }
        }
        list.push_back(PendingAccess{acc, false});
    };
    if (access.intent == AccessIntent::Read || access.intent == AccessIntent::ReadWrite) {
        PhysicalAccess read_copy = access;
        read_copy.intent = AccessIntent::Read;
        push_unique(m_pending_reads, read_copy);
    }
    if (access.intent == AccessIntent::Write || access.intent == AccessIntent::ReadWrite) {
        PhysicalAccess write_copy = access;
        write_copy.intent = AccessIntent::Write;
        push_unique(m_pending_writes, write_copy);
    }
}

void PhysicalDependencyTracker::AddUnknownAccessLocked(AccessIntent intent, AccessStage stage,
                                                       ResourceRef resource) {
    if (!m_has_active_command) {
        return;
    }
    PendingAccess unk{};
    unk.access.stage = stage;
    unk.access.resource = resource;
    unk.unknown = true;
    const auto has_unknown = [](const std::vector<PendingAccess>& list) noexcept {
        for (const PendingAccess& existing : list) {
            if (existing.unknown) {
                return true;
            }
        }
        return false;
    };
    if ((intent == AccessIntent::Read || intent == AccessIntent::ReadWrite) &&
        !has_unknown(m_pending_reads)) {
        unk.access.intent = AccessIntent::Read;
        m_pending_reads.push_back(unk);
    }
    if ((intent == AccessIntent::Write || intent == AccessIntent::ReadWrite) &&
        !has_unknown(m_pending_writes)) {
        unk.access.intent = AccessIntent::Write;
        m_pending_writes.push_back(unk);
    }
}

void PhysicalDependencyTracker::AddPhysicalAccess(const PhysicalAccess& access) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    AddPhysicalAccessLocked(access);
}

void PhysicalDependencyTracker::AddUnknownAccess(AccessIntent intent, AccessStage stage,
                                                 ResourceRef resource) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    AddUnknownAccessLocked(intent, stage, resource);
}

bool PhysicalDependencyTracker::TryAddCachedDeviceAccess(std::uint64_t device_addr,
                                                         std::uint64_t size, std::uint64_t map_gen,
                                                         AccessIntent intent, AccessStage stage,
                                                         const ResourceRef& resource,
                                                         const ImageSubresource& subresource) {
    std::scoped_lock lock{m_mutex};
    if (!m_has_active_command) {
        return true;
    }
    if (m_span_cache.empty()) {
        return false;
    }
    const std::size_t slot = static_cast<std::size_t>(
        ((device_addr >> kPageBits) * 0x9e3779b97f4a7c15ull ^ (size * 0xbf58476d1ce4e5b9ull)) &
        (kSpanCacheSize - 1));
    const CachedTranslation& entry = m_span_cache[slot];
    if (entry.mapping_gen != map_gen || entry.device_addr != device_addr || entry.size != size) {
        return false;
    }
    for (const CachedSpan& sp : entry.spans) {
        ResourceRef ref = resource;
        ref.device_addr = sp.dev_base;
        AddPhysicalAccessLocked(PhysicalAccess{
            .range = sp.phys,
            .intent = intent,
            .stage = stage,
            .resource = ref,
            .subresource = subresource,
        });
    }
    if (!entry.all_mapped || entry.spans.empty()) {
        AddUnknownAccessLocked(intent, stage, resource);
    }
    return true;
}

void PhysicalDependencyTracker::StoreAndAddCachedDeviceAccess(
    std::uint64_t device_addr, std::uint64_t size, std::uint64_t map_gen, bool all_mapped,
    std::vector<CachedSpan> spans, AccessIntent intent, AccessStage stage,
    const ResourceRef& resource, const ImageSubresource& subresource) {
    std::scoped_lock lock{m_mutex};
    if (!m_has_active_command) {
        return;
    }
    if (m_span_cache.size() != kSpanCacheSize) {
        m_span_cache.resize(kSpanCacheSize);
    }
    const std::size_t slot = static_cast<std::size_t>(
        ((device_addr >> kPageBits) * 0x9e3779b97f4a7c15ull ^ (size * 0xbf58476d1ce4e5b9ull)) &
        (kSpanCacheSize - 1));
    CachedTranslation& entry = m_span_cache[slot];
    entry.device_addr = device_addr;
    entry.size = size;
    entry.mapping_gen = map_gen;
    entry.all_mapped = all_mapped;
    entry.spans = std::move(spans);
    for (const CachedSpan& sp : entry.spans) {
        ResourceRef ref = resource;
        ref.device_addr = sp.dev_base;
        AddPhysicalAccessLocked(PhysicalAccess{
            .range = sp.phys,
            .intent = intent,
            .stage = stage,
            .resource = ref,
            .subresource = subresource,
        });
    }
    if (!entry.all_mapped || entry.spans.empty()) {
        AddUnknownAccessLocked(intent, stage, resource);
    }
}

CommandHazardSummary PhysicalDependencyTracker::CommitActiveCommandLocked() {
    const CommandRecord cmd = m_active_command;
    CommandHazardSummary summary{};
    summary.serial = cmd.serial;

    ++m_stats.total_commands;
    const std::size_t class_idx = static_cast<std::size_t>(cmd.kind);
    ++m_stats.commands_by_class[class_idx];
    bool cmd_has_unknown = false;
    for (const PendingAccess& r : m_pending_reads) {
        if (r.unknown) {
            cmd_has_unknown = true;
            break;
        }
    }
    if (!cmd_has_unknown) {
        for (const PendingAccess& w : m_pending_writes) {
            if (w.unknown) {
                cmd_has_unknown = true;
                break;
            }
        }
    }
    if (cmd_has_unknown) {
        ++m_stats.unknown_commands_by_class[class_idx];
    } else if (!m_pending_reads.empty() || !m_pending_writes.empty()) {
        ++m_stats.exact_commands_by_class[class_idx];
    }

    // Helper: checks if a query range is completely covered by live Writers with serial >=
    // `min_serial` that subsume `query`. Used only when m_unknown_writer or m_unknown_reader is
    // active (`min_serial = writer.serial + 1` for unknown_writer, `reader.serial` for
    // unknown_reader because same-command writes follow same-command reads).
    const auto covered_by_writers_from = [&](const PhysicalAccess& query,
                                             std::uint64_t min_serial) -> bool {
        bool any_candidate = false;
        for (const std::uint32_t id : m_query_scratch) {
            const LiveEntry& e = m_entries[id];
            if (e.active && e.access.intent == AccessIntent::Write && e.cmd.serial >= min_serial &&
                e.access.range.Overlaps(query.range) && WriteSubsumes(e.access, query)) {
                if (e.access.range.begin <= query.range.begin &&
                    e.access.range.end >= query.range.end) {
                    return true;
                }
                any_candidate = true;
            }
        }
        if (!any_candidate) {
            return false;
        }
        std::vector<PhysicalInterval> uncovered;
        uncovered.push_back(query.range);
        for (const std::uint32_t id : m_query_scratch) {
            const LiveEntry& e = m_entries[id];
            if (!e.active || e.access.intent != AccessIntent::Write || e.cmd.serial < min_serial) {
                continue;
            }
            if (WriteSubsumes(e.access, query)) {
                SubtractInterval(uncovered, e.access.range);
                if (uncovered.empty()) {
                    return true;
                }
            }
        }
        return uncovered.empty();
    };

    const auto record_hazard_meta = [&](const CommandRecord& producer,
                                        const PhysicalAccess* prod_access,
                                        const PhysicalAccess* cons_access) {
        if (producer.tick != cmd.tick) {
            summary.has_cross_tick = true;
            ++m_stats.cross_tick_hazards;
        }
        if (producer.queue != cmd.queue) {
            summary.has_cross_queue = true;
            ++m_stats.cross_queue_hazards;
        }
        if (producer.pass_id != cmd.pass_id) {
            ++m_stats.cross_pass_hazards;
        }
        if (prod_access != nullptr && cons_access != nullptr &&
            IsAliasConflict(*prod_access, *cons_access)) {
            summary.has_alias = true;
            ++m_stats.alias_hazards;
        }
    };

    // 1. Evaluate Reads against existing live Writers (RAW).
    for (const PendingAccess& r : m_pending_reads) {
        ++m_stats.total_accesses;
        ++m_stats.read_accesses;
        TouchResourceUse(r.access.resource, cmd);
        if (r.unknown) {
            ++m_stats.unknown_reads;
            std::uint64_t latest = 0;
            CommandRecord latest_cmd{};
            if (!m_live_writer_serials.empty()) {
                const CommandRecord& wrec = m_live_writer_serials.rbegin()->second.second;
                latest = wrec.serial;
                latest_cmd = wrec;
            }
            if (m_unknown_writer && m_unknown_writer->serial > latest) {
                latest = m_unknown_writer->serial;
                latest_cmd = *m_unknown_writer;
            }
            if (!m_writers.empty()) {
                std::vector<std::uint64_t> to_consume;
                to_consume.reserve(m_writers.size());
                for (const auto& [serial, track] : m_writers) {
                    (void)track;
                    if ((m_unknown_writer && m_unknown_writer->serial == serial) ||
                        m_live_writer_serials.find(serial) != m_live_writer_serials.end()) {
                        to_consume.push_back(serial);
                    }
                }
                for (const std::uint64_t serial : to_consume) {
                    RecordFirstConsumer(serial, cmd);
                }
            }
            if (latest != 0) {
                summary.has_raw = true;
                summary.latest_raw_producer = std::max(summary.latest_raw_producer, latest);
                ++m_stats.raw_hazards;
                record_hazard_meta(latest_cmd, nullptr, nullptr);
            }
            continue;
        }
        const bool unk_writer_unconsumed =
            m_unknown_writer && m_writers.find(m_unknown_writer->serial) != m_writers.end();
        if (!unk_writer_unconsumed) {
            // Fast path: query m_write_index directly with O(1) interior 256 KiB PageChunk
            // summaries so large buffer reads do not re-scan thousands of prior CPU writes.
            m_query_scratch.clear();
            const std::uint64_t epoch = ++m_query_epoch;
            const auto collect_writers = [&](const std::vector<std::uint32_t>& bucket,
                                             bool filter_4k_page) {
                for (const std::uint32_t id : bucket) {
                    LiveEntry& e = m_entries[id];
                    if (!e.active || e.last_seen_query == epoch) {
                        continue;
                    }
                    if (!filter_4k_page || e.access.range.Shares4KiBPage(r.access.range)) {
                        e.last_seen_query = epoch;
                        m_query_scratch.push_back(id);
                    }
                }
            };
            collect_writers(m_write_index.huge_entries, true);
            const auto gather_wmap =
                [&](const std::map<std::uint64_t, std::vector<std::uint32_t>>& map,
                    std::uint64_t shift) {
                    if (map.empty()) {
                        return;
                    }
                    const std::uint64_t first = r.access.range.begin >> shift;
                    const std::uint64_t last = (r.access.range.end - 1) >> shift;
                    if (first == last) {
                        const std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator
                            it = map.find(first);
                        if (it != map.end()) {
                            collect_writers(it->second, true);
                        }
                        return;
                    }
                    for (std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator it =
                             map.lower_bound(first);
                         it != map.end() && it->first <= last; ++it) {
                        collect_writers(it->second, true);
                    }
                };
            gather_wmap(m_write_index.super_buckets, kSuperBits);
            gather_wmap(m_write_index.mega_buckets, kMegaBits);

            if (!m_write_index.page_chunks.empty()) {
                const std::uint64_t first_chunk = r.access.range.begin >> kSuperBits;
                const std::uint64_t last_chunk = (r.access.range.end - 1) >> kSuperBits;
                const std::uint64_t first_page = r.access.range.begin >> kPageBits;
                const std::uint64_t last_page = (r.access.range.end - 1) >> kPageBits;
                for (std::map<std::uint64_t, PageChunk>::iterator cit =
                         m_write_index.page_chunks.lower_bound(first_chunk);
                     cit != m_write_index.page_chunks.end() && cit->first <= last_chunk; ++cit) {
                    PageChunk& chunk = cit->second;
                    const std::uint64_t chunk_begin = cit->first << kSuperBits;
                    const std::uint64_t chunk_end = (cit->first + 1) << kSuperBits;
                    const bool full_chunk =
                        r.access.range.begin <= chunk_begin && r.access.range.end >= chunk_end;
                    if (full_chunk) {
                        if (chunk.summary_dirty) {
                            RefreshPageChunkSummary(chunk);
                        }
                        if (!chunk.has_image_entry && !chunk.has_unconsumed &&
                            chunk.max_serial != 0) {
                            summary.has_raw = true;
                            summary.latest_raw_producer =
                                std::max(summary.latest_raw_producer, chunk.max_serial);
                            ++m_stats.raw_hazards;
                            record_hazard_meta(
                                chunk.latest_cmd,
                                chunk.has_multiple_resources ? nullptr : &chunk.sample_access,
                                &r.access);
                            continue;
                        }
                        if (!chunk.has_image_entry && chunk.has_unconsumed) {
                            // All entries in this fully contained chunk will be consumed below.
                            chunk.has_unconsumed = false;
                        }
                    }
                    if (first_page == last_page) {
                        const std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator
                            pit = chunk.pages.find(first_page);
                        if (pit != chunk.pages.end()) {
                            collect_writers(pit->second, false);
                        }
                    } else {
                        for (std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator
                                 pit = chunk.pages.lower_bound(first_page);
                             pit != chunk.pages.end() && pit->first <= last_page; ++pit) {
                            collect_writers(pit->second, false);
                        }
                    }
                }
            }
        } else {
            GatherOverlappingEntries(m_write_index, r.access.range, m_query_scratch);
        }
        for (const std::uint32_t id : m_query_scratch) {
            const LiveEntry& e = m_entries[id];
            if (!e.active || e.access.intent != AccessIntent::Write) {
                continue;
            }
            if (!e.access.range.Overlaps(r.access.range)) {
                ++m_stats.page_only_false_deps;
                continue;
            }
            if (!AccessesOverlap(e.access, r.access)) {
                ++m_stats.subresource_disjoint_avoided;
                continue;
            }
            summary.has_raw = true;
            summary.latest_raw_producer = std::max(summary.latest_raw_producer, e.cmd.serial);
            ++m_stats.raw_hazards;
            RecordFirstConsumer(e.cmd.serial, cmd);
            record_hazard_meta(e.cmd, &e.access, &r.access);
        }
        if (m_unknown_writer &&
            (summary.latest_raw_producer <= m_unknown_writer->serial || unk_writer_unconsumed) &&
            !covered_by_writers_from(r.access, m_unknown_writer->serial + 1)) {
            summary.has_raw = true;
            summary.latest_raw_producer =
                std::max(summary.latest_raw_producer, m_unknown_writer->serial);
            ++m_stats.raw_hazards;
            RecordFirstConsumer(m_unknown_writer->serial, cmd);
            record_hazard_meta(*m_unknown_writer, nullptr, nullptr);
        }
    }

    // 2. Evaluate Writes against existing live Readers (WAR) and Writers (WAW).
    bool had_unknown_write = false;
    for (const PendingAccess& w : m_pending_writes) {
        ++m_stats.total_accesses;
        ++m_stats.write_accesses;
        TouchResourceUse(w.access.resource, cmd);
        if (w.unknown) {
            ++m_stats.unknown_writes;
            had_unknown_write = true;
            std::uint64_t latest_w = 0;
            std::uint64_t latest_r = 0;
            CommandRecord latest_w_cmd{};
            CommandRecord latest_r_cmd{};
            if (!m_live_writer_serials.empty()) {
                const CommandRecord& wrec = m_live_writer_serials.rbegin()->second.second;
                latest_w = wrec.serial;
                latest_w_cmd = wrec;
            }
            if (!m_live_reader_serials.empty()) {
                const CommandRecord& rrec = m_live_reader_serials.rbegin()->second.second;
                latest_r = rrec.serial;
                latest_r_cmd = rrec;
            }
            if (m_unknown_writer && m_unknown_writer->serial > latest_w) {
                latest_w = m_unknown_writer->serial;
                latest_w_cmd = *m_unknown_writer;
            }
            if (m_unknown_reader && m_unknown_reader->serial > latest_r) {
                latest_r = m_unknown_reader->serial;
                latest_r_cmd = *m_unknown_reader;
            }
            if (!m_writers.empty()) {
                std::vector<std::uint64_t> to_consume;
                to_consume.reserve(m_writers.size());
                for (const auto& [serial, track] : m_writers) {
                    (void)track;
                    if ((m_unknown_writer && m_unknown_writer->serial == serial) ||
                        m_live_writer_serials.find(serial) != m_live_writer_serials.end()) {
                        to_consume.push_back(serial);
                    }
                }
                for (const std::uint64_t serial : to_consume) {
                    RecordFirstConsumer(serial, cmd);
                }
            }
            if (latest_w != 0) {
                summary.has_waw = true;
                summary.latest_waw_producer = std::max(summary.latest_waw_producer, latest_w);
                ++m_stats.waw_hazards;
                record_hazard_meta(latest_w_cmd, nullptr, nullptr);
            }
            if (latest_r != 0) {
                summary.has_war = true;
                summary.latest_war_producer = std::max(summary.latest_war_producer, latest_r);
                ++m_stats.war_hazards;
                record_hazard_meta(latest_r_cmd, nullptr, nullptr);
            }
            continue;
        }
        GatherOverlappingEntries(m_read_index, w.access.range, m_query_scratch);
        for (const std::uint32_t id : m_query_scratch) {
            const LiveEntry& e = m_entries[id];
            if (!e.active) {
                continue;
            }
            if (!e.access.range.Overlaps(w.access.range)) {
                ++m_stats.page_only_false_deps;
                continue;
            }
            if (!AccessesOverlap(e.access, w.access)) {
                ++m_stats.subresource_disjoint_avoided;
                continue;
            }
            summary.has_war = true;
            summary.latest_war_producer = std::max(summary.latest_war_producer, e.cmd.serial);
            ++m_stats.war_hazards;
            record_hazard_meta(e.cmd, &e.access, &w.access);
        }
        GatherOverlappingEntries(m_write_index, w.access.range, m_query_scratch);
        for (const std::uint32_t id : m_query_scratch) {
            const LiveEntry& e = m_entries[id];
            if (!e.active) {
                continue;
            }
            if (!e.access.range.Overlaps(w.access.range)) {
                ++m_stats.page_only_false_deps;
                continue;
            }
            if (!AccessesOverlap(e.access, w.access)) {
                ++m_stats.subresource_disjoint_avoided;
                continue;
            }
            summary.has_waw = true;
            summary.latest_waw_producer = std::max(summary.latest_waw_producer, e.cmd.serial);
            ++m_stats.waw_hazards;
            RecordFirstConsumer(e.cmd.serial, cmd);
            record_hazard_meta(e.cmd, &e.access, &w.access);
        }
        const bool w_unk_writer_unconsumed =
            m_unknown_writer && m_writers.find(m_unknown_writer->serial) != m_writers.end();
        if (m_unknown_writer &&
            (summary.latest_waw_producer <= m_unknown_writer->serial || w_unk_writer_unconsumed) &&
            !covered_by_writers_from(w.access, m_unknown_writer->serial + 1)) {
            summary.has_waw = true;
            summary.latest_waw_producer =
                std::max(summary.latest_waw_producer, m_unknown_writer->serial);
            ++m_stats.waw_hazards;
            RecordFirstConsumer(m_unknown_writer->serial, cmd);
            record_hazard_meta(*m_unknown_writer, nullptr, nullptr);
        }
        if (m_unknown_reader && summary.latest_war_producer < m_unknown_reader->serial &&
            !covered_by_writers_from(w.access, m_unknown_reader->serial)) {
            summary.has_war = true;
            summary.latest_war_producer =
                std::max(summary.latest_war_producer, m_unknown_reader->serial);
            ++m_stats.war_hazards;
            record_hazard_meta(*m_unknown_reader, nullptr, nullptr);
        }
    }

    // 3. Intra-command RW detection.
    for (const PendingAccess& r : m_pending_reads) {
        for (const PendingAccess& w : m_pending_writes) {
            if (r.unknown || w.unknown || AccessesOverlap(r.access, w.access)) {
                summary.has_intra_rw = true;
                ++m_stats.intra_command_rw;
                break;
            }
        }
        if (summary.has_intra_rw) {
            break;
        }
    }

    // 4. Update live physical state: apply writes (trimming subsumed prior entries), then readers
    //    that are NOT subsumed by this command's own writes.
    if (had_unknown_write) {
        ClearAllLiveEntries();
        m_writers.clear();
        m_unknown_writer = cmd;
    } else {
        for (const PendingAccess& w : m_pending_writes) {
            GatherOverlappingEntries(m_write_index, w.access.range, m_trim_scratch);
            for (const std::uint32_t id : m_trim_scratch) {
                const LiveEntry& e = m_entries[id];
                if (!e.active || !e.access.range.Overlaps(w.access.range)) {
                    continue;
                }
                if (WriteSubsumes(w.access, e.access)) {
                    ApplyWriteTrim(id, w.access.range);
                }
            }
            GatherOverlappingEntries(m_read_index, w.access.range, m_trim_scratch);
            for (const std::uint32_t id : m_trim_scratch) {
                const LiveEntry& e = m_entries[id];
                if (!e.active || !e.access.range.Overlaps(w.access.range)) {
                    continue;
                }
                if (WriteSubsumes(w.access, e.access)) {
                    ApplyWriteTrim(id, w.access.range);
                }
            }
        }
        for (const PendingAccess& w : m_pending_writes) {
            AllocEntry(w.access, cmd);
        }
        // Insert reads (subtracting any bytes overwritten by this command's own subsuming writes,
        // and trimming strictly subsumed older same-queue reads of the same resource).
        std::vector<PhysicalInterval> surviving;
        for (const PendingAccess& r : m_pending_reads) {
            if (r.unknown) {
                m_unknown_reader = cmd;
                continue;
            }
            surviving.clear();
            surviving.push_back(r.access.range);
            for (const PendingAccess& w : m_pending_writes) {
                if (WriteSubsumes(w.access, r.access)) {
                    SubtractInterval(surviving, w.access.range);
                    if (surviving.empty()) {
                        break;
                    }
                }
            }
            for (const PhysicalInterval& iv : surviving) {
                PhysicalAccess piece = r.access;
                const std::uint64_t delta = iv.begin - r.access.range.begin;
                piece.range = iv;
                if (piece.resource.device_addr != 0) {
                    piece.resource.device_addr += delta;
                }
                GatherOverlappingEntries(m_read_index, piece.range, m_trim_scratch);
                for (const std::uint32_t id : m_trim_scratch) {
                    const LiveEntry& e = m_entries[id];
                    if (!e.active || e.cmd.queue != cmd.queue ||
                        !e.access.range.Overlaps(piece.range)) {
                        continue;
                    }
                    if (ReadSubsumes(piece, e.access)) {
                        ApplyWriteTrim(id, piece.range);
                    }
                }
                AllocEntry(piece, cmd);
            }
        }
    }

    // 5. Register producer for first-consumer distance tracking & transfer/barrier evidence.
    if (!m_pending_writes.empty()) {
        m_writers[cmd.serial] = ProducerTrack{
            .kind = cmd.kind,
            .tick = cmd.tick,
            .queue = cmd.queue,
            .consumed = false,
        };
        if (IsComputeClass(cmd.kind)) {
            ++m_stats.compute_with_writes;
        }
        ++m_unbarriered_writes;
    }

    if (IsTransferClass(cmd.kind)) {
        ++m_stats.transfer_commands;
        if (m_last_command_serial != 0 && IsTransferClass(m_last_command_class)) {
            const bool depends_on_prev =
                summary.latest_raw_producer == m_last_command_serial ||
                summary.latest_war_producer == m_last_command_serial ||
                summary.latest_waw_producer == m_last_command_serial;
            if (depends_on_prev) {
                ++m_stats.adjacent_dependent_transfers;
            } else {
                ++m_stats.adjacent_independent_transfers;
            }
        }
    }

    m_last_command_serial = cmd.serial;
    m_last_command_class = cmd.kind;
    m_stats.live_entries = m_live_entry_count;
    m_stats.live_pages = m_write_index.page_count + m_read_index.page_count +
                         m_write_index.super_buckets.size() + m_read_index.super_buckets.size() +
                         m_write_index.mega_buckets.size() + m_read_index.mega_buckets.size();
    m_stats.live_large_entries =
        m_write_index.huge_entries.size() + m_read_index.huge_entries.size();
    return summary;
}

CommandHazardSummary PhysicalDependencyTracker::EndCommand() {
    if (!Enabled()) {
        return {};
    }
    std::scoped_lock lock{m_mutex};
    if (!m_has_active_command) {
        return {};
    }
    const CommandRecord cmd = m_active_command;
    const CommandHazardSummary actual = CommitActiveCommandLocked();

    if (m_oracle_enabled) {
        std::vector<OrderedReferenceOracle::RecordedAccess> o_reads;
        std::vector<OrderedReferenceOracle::RecordedAccess> o_writes;
        o_reads.reserve(m_pending_reads.size());
        o_writes.reserve(m_pending_writes.size());
        for (const PendingAccess& r : m_pending_reads) {
            o_reads.push_back(OrderedReferenceOracle::RecordedAccess{r.access, r.unknown});
        }
        for (const PendingAccess& w : m_pending_writes) {
            o_writes.push_back(OrderedReferenceOracle::RecordedAccess{w.access, w.unknown});
        }

        CommandHazardSummary tested = actual;
        const std::size_t class_idx = static_cast<std::size_t>(cmd.kind);
        const auto compare_oracle = [&](const CommandHazardSummary& expected,
                                        const CommandHazardSummary& got) {
            ++m_stats.oracle_checked_commands;
            ++m_stats.oracle_checked_by_class[class_idx];
            bool mismatch = false;
            if (expected.has_raw && !got.has_raw) {
                ++m_stats.oracle_missed_raw;
                mismatch = true;
            }
            if (expected.has_war && !got.has_war) {
                ++m_stats.oracle_missed_war;
                mismatch = true;
            }
            if (expected.has_waw && !got.has_waw) {
                ++m_stats.oracle_missed_waw;
                mismatch = true;
            }
            if (!expected.has_raw && got.has_raw) {
                ++m_stats.oracle_false_pos_raw;
                mismatch = true;
            }
            if (!expected.has_war && got.has_war) {
                ++m_stats.oracle_false_pos_war;
                mismatch = true;
            }
            if (!expected.has_waw && got.has_waw) {
                ++m_stats.oracle_false_pos_waw;
                mismatch = true;
            }
            if (expected.latest_raw_producer != got.latest_raw_producer ||
                expected.latest_war_producer != got.latest_war_producer ||
                expected.latest_waw_producer != got.latest_waw_producer) {
                ++m_stats.oracle_producer_mismatch;
                mismatch = true;
            }
            if (mismatch) {
                ++m_stats.oracle_mismatches_by_class[class_idx];
            }
        };
        if (m_shadow_tracker) {
            if (m_oracle.CommandCount() >= m_oracle_window_commands) {
                m_oracle.Reset();
                m_shadow_tracker->Reset();
                ++m_stats.oracle_window_resets;
            }
            const CommandDescriptor sdesc{
                .kind = cmd.kind,
                .tick = cmd.tick,
                .queue = cmd.queue,
                .pass_id = cmd.pass_id,
                .mapping_gen = cmd.mapping_gen,
                .gpu_mapping_gen = cmd.gpu_mapping_gen,
                .address_space = cmd.address_space,
            };
            (void)m_shadow_tracker->BeginCommand(sdesc);
            for (const PendingAccess& r : m_pending_reads) {
                if (r.unknown) {
                    m_shadow_tracker->AddUnknownAccess(AccessIntent::Read, r.access.stage,
                                                       r.access.resource);
                } else {
                    m_shadow_tracker->AddPhysicalAccess(r.access);
                }
            }
            for (const PendingAccess& w : m_pending_writes) {
                if (w.unknown) {
                    m_shadow_tracker->AddUnknownAccess(AccessIntent::Write, w.access.stage,
                                                       w.access.resource);
                } else {
                    m_shadow_tracker->AddPhysicalAccess(w.access);
                }
            }
            tested = m_shadow_tracker->EndCommand();
            CommandRecord shadow_cmd = cmd;
            shadow_cmd.serial = tested.serial;
            const CommandHazardSummary expected =
                m_oracle.EvaluateAndAppend(shadow_cmd, o_reads, o_writes);
            compare_oracle(expected, tested);
        } else {
            const CommandHazardSummary expected =
                m_oracle.EvaluateAndAppend(cmd, o_reads, o_writes);
            compare_oracle(expected, actual);
        }
    }

    m_pending_reads.clear();
    m_pending_writes.clear();
    m_has_active_command = false;
    return actual;
}

void PhysicalDependencyTracker::RecordBarrier(std::uint64_t /*tick*/, QueueId /*queue*/,
                                              std::uint32_t /*pass_id*/,
                                              std::uint64_t /*mapping_gen*/) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    ++m_stats.total_commands;
    ++m_stats.commands_by_class[static_cast<std::size_t>(CommandClass::Barrier)];
    ++m_stats.barriers_total;
    if (m_unbarriered_writes == 0) {
        ++m_stats.barriers_without_hazard;
    }
    m_unbarriered_writes = 0;
}

void PhysicalDependencyTracker::RecordMappingChange(std::uint64_t new_mapping_gen) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    ++m_stats.total_commands;
    ++m_stats.commands_by_class[static_cast<std::size_t>(CommandClass::MappingChange)];
    ++m_stats.mapping_changes;
    if (new_mapping_gen > m_latest_mapping_gen) {
        m_latest_mapping_gen = new_mapping_gen;
    }
}

void PhysicalDependencyTracker::RecordResourceRetire(ResourceDomain domain, std::uint64_t id,
                                                     std::uint64_t version,
                                                     const TimelinePoint& retire_point,
                                                     const TimelinePoint& completed_point) {
    if (!Enabled() || id == 0 || domain == ResourceDomain::Raw) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    ++m_stats.total_commands;
    ++m_stats.commands_by_class[static_cast<std::size_t>(CommandClass::ResourceRetire)];
    ++m_stats.resource_retirements;
    ResourceLife& life = m_resource_life[ResourceKey{domain, id}];
    // Invariant I4: if retiring with an empty point (immediate destroy), every prior use must
    // already be completed; if retiring onto a deferred timeline point, that point must be >=
    // every recorded use of this resource on every queue.
    if (retire_point.Empty()) {
        if (!life.last_use.IsSatisfiedBy(completed_point)) {
            ++m_stats.lifetime_violations;
        }
    } else if (!life.last_use.IsSatisfiedBy(retire_point)) {
        ++m_stats.lifetime_violations;
    }
    if (!life.has_retired_version || version > life.retired_version) {
        life.retired_version = version;
        life.has_retired_version = true;
    }
}

std::vector<PhysicalDependencyTracker::LiveSpanOwner>
PhysicalDependencyTracker::QueryLiveProducers(const PhysicalInterval& range) {
    std::scoped_lock lock{m_mutex};
    std::vector<LiveSpanOwner> out;
    if (!range.Valid()) {
        return out;
    }
    GatherOverlappingEntries(m_write_index, range, m_query_scratch);
    for (const std::uint32_t id : m_query_scratch) {
        const LiveEntry& e = m_entries[id];
        if (!e.active || !e.access.range.Overlaps(range)) {
            continue;
        }
        out.push_back(LiveSpanOwner{
            .range = e.access.range,
            .cmd = e.cmd,
            .resource = e.access.resource,
            .subresource = e.access.subresource,
        });
    }
    std::sort(out.begin(), out.end(), [](const LiveSpanOwner& a, const LiveSpanOwner& b) noexcept {
        if (a.range.begin != b.range.begin) {
            return a.range.begin < b.range.begin;
        }
        return a.cmd.serial < b.cmd.serial;
    });
    return out;
}

std::vector<PhysicalDependencyTracker::LiveSpanOwner>
PhysicalDependencyTracker::QueryLiveReaders(const PhysicalInterval& range) {
    std::scoped_lock lock{m_mutex};
    std::vector<LiveSpanOwner> out;
    if (!range.Valid()) {
        return out;
    }
    GatherOverlappingEntries(m_read_index, range, m_query_scratch);
    for (const std::uint32_t id : m_query_scratch) {
        const LiveEntry& e = m_entries[id];
        if (!e.active || !e.access.range.Overlaps(range)) {
            continue;
        }
        out.push_back(LiveSpanOwner{
            .range = e.access.range,
            .cmd = e.cmd,
            .resource = e.access.resource,
            .subresource = e.access.subresource,
        });
    }
    std::sort(out.begin(), out.end(), [](const LiveSpanOwner& a, const LiveSpanOwner& b) noexcept {
        if (a.cmd.queue != b.cmd.queue) {
            return static_cast<std::uint8_t>(a.cmd.queue) <
                   static_cast<std::uint8_t>(b.cmd.queue);
        }
        if (a.cmd.serial != b.cmd.serial) {
            return a.cmd.serial < b.cmd.serial;
        }
        return a.range.begin < b.range.begin;
    });
    return out;
}

DependencyStats PhysicalDependencyTracker::GetStats() const {
    std::scoped_lock lock{m_mutex};
    return m_stats;
}

std::string PhysicalDependencyTracker::FormatReport() const {
    const DependencyStats s = GetStats();
    char buf[2048];
    std::string out;
    std::snprintf(
        buf, sizeof(buf),
        "  physical dependencies: commands %llu, accesses %llu (reads %llu, writes %llu, "
        "unknown_r %llu, unknown_w %llu)\n"
        "  hazards: RAW %llu, WAR %llu, WAW %llu, intra_rw %llu, alias %llu, "
        "cross_tick %llu, cross_queue %llu, cross_pass %llu\n"
        "  precision: page_only_false_deps %llu, subresource_disjoint_avoided %llu, "
        "live_entries %zu (peak %zu, pages %zu, large %zu)\n"
        "  invariants: mapping_changes %llu, stale_mapping %llu, retires %llu, "
        "lifetime_violations %llu, stale_version %llu\n"
        "  lot3/4 readiness: first_consumers %llu, compute_writes %llu "
        "(immediate %llu, delayed %llu, avg_indep_cmds %.2f, same_sub %llu, cross_sub %llu), "
        "transfers %llu (adj_indep %llu, adj_dep %llu), barriers %llu (no_hazard %llu)\n",
        static_cast<unsigned long long>(s.total_commands),
        static_cast<unsigned long long>(s.total_accesses),
        static_cast<unsigned long long>(s.read_accesses),
        static_cast<unsigned long long>(s.write_accesses),
        static_cast<unsigned long long>(s.unknown_reads),
        static_cast<unsigned long long>(s.unknown_writes),
        static_cast<unsigned long long>(s.raw_hazards),
        static_cast<unsigned long long>(s.war_hazards),
        static_cast<unsigned long long>(s.waw_hazards),
        static_cast<unsigned long long>(s.intra_command_rw),
        static_cast<unsigned long long>(s.alias_hazards),
        static_cast<unsigned long long>(s.cross_tick_hazards),
        static_cast<unsigned long long>(s.cross_queue_hazards),
        static_cast<unsigned long long>(s.cross_pass_hazards),
        static_cast<unsigned long long>(s.page_only_false_deps),
        static_cast<unsigned long long>(s.subresource_disjoint_avoided), s.live_entries,
        s.peak_live_entries, s.live_pages, s.live_large_entries,
        static_cast<unsigned long long>(s.mapping_changes),
        static_cast<unsigned long long>(s.stale_mapping_accesses),
        static_cast<unsigned long long>(s.resource_retirements),
        static_cast<unsigned long long>(s.lifetime_violations),
        static_cast<unsigned long long>(s.stale_version_accesses),
        static_cast<unsigned long long>(s.first_consumers_recorded),
        static_cast<unsigned long long>(s.compute_with_writes),
        static_cast<unsigned long long>(s.compute_immediate_consumer),
        static_cast<unsigned long long>(s.compute_delayed_consumer),
        s.compute_delayed_consumer != 0
            ? static_cast<double>(s.compute_independent_cmds_sum) /
                  static_cast<double>(s.compute_delayed_consumer)
            : 0.0,
        static_cast<unsigned long long>(s.compute_same_submission_consumer),
        static_cast<unsigned long long>(s.compute_cross_submission_consumer),
        static_cast<unsigned long long>(s.transfer_commands),
        static_cast<unsigned long long>(s.adjacent_independent_transfers),
        static_cast<unsigned long long>(s.adjacent_dependent_transfers),
        static_cast<unsigned long long>(s.barriers_total),
        static_cast<unsigned long long>(s.barriers_without_hazard));
    out += buf;

    if (s.oracle_checked_commands != 0) {
        std::snprintf(
            buf, sizeof(buf),
            "  oracle check: commands %llu, window_resets %llu, missed (RAW %llu, WAR %llu, WAW %llu), "
            "false_pos (RAW %llu, WAR %llu, WAW %llu), producer_mismatch %llu\n",
            static_cast<unsigned long long>(s.oracle_checked_commands),
            static_cast<unsigned long long>(s.oracle_window_resets),
            static_cast<unsigned long long>(s.oracle_missed_raw),
            static_cast<unsigned long long>(s.oracle_missed_war),
            static_cast<unsigned long long>(s.oracle_missed_waw),
            static_cast<unsigned long long>(s.oracle_false_pos_raw),
            static_cast<unsigned long long>(s.oracle_false_pos_war),
            static_cast<unsigned long long>(s.oracle_false_pos_waw),
            static_cast<unsigned long long>(s.oracle_producer_mismatch));
        out += buf;
    }

    out += "  coverage by class:";
    bool first = true;
    for (std::size_t i = 0; i < s.commands_by_class.size(); ++i) {
        if (s.commands_by_class[i] == 0) {
            continue;
        }
        if (s.unknown_commands_by_class[i] != 0 || s.oracle_mismatches_by_class[i] != 0) {
            std::snprintf(buf, sizeof(buf), "%s %s=%llu(exact=%llu,unk=%llu,mis=%llu)",
                          first ? "" : ",", CommandClassName(static_cast<CommandClass>(i)),
                          static_cast<unsigned long long>(s.commands_by_class[i]),
                          static_cast<unsigned long long>(s.exact_commands_by_class[i]),
                          static_cast<unsigned long long>(s.unknown_commands_by_class[i]),
                          static_cast<unsigned long long>(s.oracle_mismatches_by_class[i]));
        } else {
            std::snprintf(buf, sizeof(buf), "%s %s=%llu", first ? "" : ",",
                          CommandClassName(static_cast<CommandClass>(i)),
                          static_cast<unsigned long long>(s.commands_by_class[i]));
        }
        out += buf;
        first = false;
    }
    if (first) {
        out += " none";
    }
    out += '\n';
    return out;
}

namespace {
std::atomic<std::uint64_t> g_next_resource_uid{1};
std::atomic<PhysicalDependencyTracker*> g_active_dependency_tracker{nullptr};
} // namespace

std::uint64_t NextResourceUid() noexcept {
    return g_next_resource_uid.fetch_add(1, std::memory_order_relaxed);
}

PhysicalDependencyTracker* ActiveDependencyTracker() noexcept {
    return g_active_dependency_tracker.load(std::memory_order_acquire);
}

void SetActiveDependencyTracker(PhysicalDependencyTracker* tracker) noexcept {
    g_active_dependency_tracker.store(tracker, std::memory_order_release);
}

void ClearActiveDependencyTracker(PhysicalDependencyTracker* expected) noexcept {
    g_active_dependency_tracker.compare_exchange_strong(expected, nullptr,
                                                        std::memory_order_acq_rel);
}

} // namespace VideoCommon::Coherence
