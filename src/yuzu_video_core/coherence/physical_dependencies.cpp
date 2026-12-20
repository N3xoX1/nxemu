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

    for (std::size_t j = 0; j < m_commands.size(); ++j) {
        const RecordedCommand& prev = m_commands[j];
        // Check prior Writes against current Reads (RAW) and current Writes (WAW).
        for (const RecordedAccess& pw : prev.writes) {
            if (!compute_live_intervals(j, pw, false, live)) {
                continue;
            }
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
                }
            }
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
                }
            }
        }
        // Check prior Reads against current Writes (WAR).
        for (const RecordedAccess& pr : prev.reads) {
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
    m_page_buckets.clear();
    m_large_entries.clear();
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
    e.is_large = access.range.Size() > kSmallSpanThreshold;
    ++m_live_entry_count;
    if (m_live_entry_count > m_stats.peak_live_entries) {
        m_stats.peak_live_entries = m_live_entry_count;
    }
    IndexEntry(id);
    return id;
}

void PhysicalDependencyTracker::FreeEntry(std::uint32_t entry_id) {
    LiveEntry& e = m_entries[entry_id];
    if (!e.active) {
        return;
    }
    UnindexEntry(entry_id);
    e.active = false;
    m_free_entries.push_back(entry_id);
    --m_live_entry_count;
}

void PhysicalDependencyTracker::IndexEntry(std::uint32_t entry_id) {
    const LiveEntry& e = m_entries[entry_id];
    if (e.is_large) {
        m_large_entries.push_back(entry_id);
        return;
    }
    const std::uint64_t first_page = e.access.range.begin >> kPageBits;
    const std::uint64_t last_page = (e.access.range.end - 1) >> kPageBits;
    for (std::uint64_t p = first_page; p <= last_page; ++p) {
        m_page_buckets[p].push_back(entry_id);
    }
}

void PhysicalDependencyTracker::UnindexEntry(std::uint32_t entry_id) {
    const LiveEntry& e = m_entries[entry_id];
    if (e.is_large) {
        const std::vector<std::uint32_t>::iterator it =
            std::find(m_large_entries.begin(), m_large_entries.end(), entry_id);
        if (it != m_large_entries.end()) {
            *it = m_large_entries.back();
            m_large_entries.pop_back();
        }
        return;
    }
    const std::uint64_t first_page = e.access.range.begin >> kPageBits;
    const std::uint64_t last_page = (e.access.range.end - 1) >> kPageBits;
    for (std::uint64_t p = first_page; p <= last_page; ++p) {
        const std::unordered_map<std::uint64_t, std::vector<std::uint32_t>>::iterator bucket_it =
            m_page_buckets.find(p);
        if (bucket_it == m_page_buckets.end()) {
            continue;
        }
        std::vector<std::uint32_t>& vec = bucket_it->second;
        const std::vector<std::uint32_t>::iterator it = std::find(vec.begin(), vec.end(), entry_id);
        if (it != vec.end()) {
            *it = vec.back();
            vec.pop_back();
        }
        if (vec.empty()) {
            m_page_buckets.erase(bucket_it);
        }
    }
}

void PhysicalDependencyTracker::GatherOverlappingEntries(const PhysicalInterval& range,
                                                         std::vector<std::uint32_t>& out) {
    out.clear();
    if (!range.Valid()) {
        return;
    }
    const std::uint64_t epoch = ++m_query_epoch;
    for (const std::uint32_t id : m_large_entries) {
        LiveEntry& e = m_entries[id];
        if (!e.active || e.last_seen_query == epoch) {
            continue;
        }
        if (e.access.range.Shares4KiBPage(range)) {
            e.last_seen_query = epoch;
            out.push_back(id);
        }
    }
    if (m_page_buckets.empty()) {
        return;
    }
    const std::uint64_t first_page = range.begin >> kPageBits;
    const std::uint64_t last_page = (range.end - 1) >> kPageBits;
    const std::uint64_t query_pages = last_page - first_page + 1;
    if (query_pages <= m_page_buckets.size()) {
        for (std::uint64_t p = first_page; p <= last_page; ++p) {
            const std::unordered_map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator it =
                m_page_buckets.find(p);
            if (it == m_page_buckets.end()) {
                continue;
            }
            for (const std::uint32_t id : it->second) {
                LiveEntry& e = m_entries[id];
                if (e.active && e.last_seen_query != epoch) {
                    e.last_seen_query = epoch;
                    out.push_back(id);
                }
            }
        }
    } else {
        for (const auto& [page, bucket] : m_page_buckets) {
            if (page < first_page || page > last_page) {
                continue;
            }
            for (const std::uint32_t id : bucket) {
                LiveEntry& e = m_entries[id];
                if (e.active && e.last_seen_query != epoch) {
                    e.last_seen_query = epoch;
                    out.push_back(id);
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
    it->second.consumed = true;
    ++m_stats.first_consumers_recorded;
    if (IsComputeClass(it->second.kind)) {
        const std::uint64_t distance =
            consumer.serial > producer_serial ? consumer.serial - producer_serial : 1;
        if (distance <= 1) {
            ++m_stats.compute_immediate_consumer;
        } else {
            ++m_stats.compute_delayed_consumer;
            m_stats.compute_independent_cmds_sum += distance - 1;
        }
        if (consumer.tick == it->second.tick && consumer.queue == it->second.queue) {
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

void PhysicalDependencyTracker::AddPhysicalAccess(const PhysicalAccess& access) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    if (!m_has_active_command) {
        return;
    }
    if (!access.range.Valid()) {
        PendingAccess unk{};
        unk.access = access;
        unk.unknown = true;
        if (access.intent == AccessIntent::Read || access.intent == AccessIntent::ReadWrite) {
            m_pending_reads.push_back(unk);
        }
        if (access.intent == AccessIntent::Write || access.intent == AccessIntent::ReadWrite) {
            m_pending_writes.push_back(unk);
        }
        return;
    }
    if (access.intent == AccessIntent::Read || access.intent == AccessIntent::ReadWrite) {
        PhysicalAccess read_copy = access;
        read_copy.intent = AccessIntent::Read;
        m_pending_reads.push_back(PendingAccess{read_copy, false});
    }
    if (access.intent == AccessIntent::Write || access.intent == AccessIntent::ReadWrite) {
        PhysicalAccess write_copy = access;
        write_copy.intent = AccessIntent::Write;
        m_pending_writes.push_back(PendingAccess{write_copy, false});
    }
}

void PhysicalDependencyTracker::AddUnknownAccess(AccessIntent intent, AccessStage stage,
                                                 ResourceRef resource) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    if (!m_has_active_command) {
        return;
    }
    PendingAccess unk{};
    unk.access.stage = stage;
    unk.access.resource = resource;
    unk.unknown = true;
    if (intent == AccessIntent::Read || intent == AccessIntent::ReadWrite) {
        unk.access.intent = AccessIntent::Read;
        m_pending_reads.push_back(unk);
    }
    if (intent == AccessIntent::Write || intent == AccessIntent::ReadWrite) {
        unk.access.intent = AccessIntent::Write;
        m_pending_writes.push_back(unk);
    }
}

CommandHazardSummary PhysicalDependencyTracker::CommitActiveCommandLocked() {
    const CommandRecord cmd = m_active_command;
    CommandHazardSummary summary{};
    summary.serial = cmd.serial;

    ++m_stats.total_commands;
    ++m_stats.commands_by_class[static_cast<std::size_t>(cmd.kind)];

    // Helper: checks if a query range is completely covered by live Writers with serial >=
    // `min_serial` that subsume `query`. Used only when m_unknown_writer or m_unknown_reader is
    // active (`min_serial = writer.serial + 1` for unknown_writer, `reader.serial` for
    // unknown_reader because same-command writes follow same-command reads).
    const auto covered_by_writers_from = [&](const PhysicalAccess& query,
                                             std::uint64_t min_serial) -> bool {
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
            for (const LiveEntry& e : m_entries) {
                if (!e.active || e.access.intent != AccessIntent::Write) {
                    continue;
                }
                if (e.cmd.serial > latest) {
                    latest = e.cmd.serial;
                    latest_cmd = e.cmd;
                }
                RecordFirstConsumer(e.cmd.serial, cmd);
            }
            if (m_unknown_writer && m_unknown_writer->serial > latest) {
                latest = m_unknown_writer->serial;
                latest_cmd = *m_unknown_writer;
                RecordFirstConsumer(m_unknown_writer->serial, cmd);
            }
            if (latest != 0) {
                summary.has_raw = true;
                summary.latest_raw_producer = std::max(summary.latest_raw_producer, latest);
                ++m_stats.raw_hazards;
                record_hazard_meta(latest_cmd, nullptr, nullptr);
            }
            continue;
        }
        GatherOverlappingEntries(r.access.range, m_query_scratch);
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
        if (m_unknown_writer && !covered_by_writers_from(r.access, m_unknown_writer->serial + 1)) {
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
            for (const LiveEntry& e : m_entries) {
                if (!e.active) {
                    continue;
                }
                if (e.access.intent == AccessIntent::Write) {
                    if (e.cmd.serial > latest_w) {
                        latest_w = e.cmd.serial;
                        latest_w_cmd = e.cmd;
                    }
                    RecordFirstConsumer(e.cmd.serial, cmd);
                } else {
                    if (e.cmd.serial > latest_r) {
                        latest_r = e.cmd.serial;
                        latest_r_cmd = e.cmd;
                    }
                }
            }
            if (m_unknown_writer && m_unknown_writer->serial > latest_w) {
                latest_w = m_unknown_writer->serial;
                latest_w_cmd = *m_unknown_writer;
                RecordFirstConsumer(m_unknown_writer->serial, cmd);
            }
            if (m_unknown_reader && m_unknown_reader->serial > latest_r) {
                latest_r = m_unknown_reader->serial;
                latest_r_cmd = *m_unknown_reader;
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
        GatherOverlappingEntries(w.access.range, m_query_scratch);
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
            if (e.access.intent == AccessIntent::Write) {
                summary.has_waw = true;
                summary.latest_waw_producer = std::max(summary.latest_waw_producer, e.cmd.serial);
                ++m_stats.waw_hazards;
                RecordFirstConsumer(e.cmd.serial, cmd);
            } else {
                summary.has_war = true;
                summary.latest_war_producer = std::max(summary.latest_war_producer, e.cmd.serial);
                ++m_stats.war_hazards;
            }
            record_hazard_meta(e.cmd, &e.access, &w.access);
        }
        if (m_unknown_writer && !covered_by_writers_from(w.access, m_unknown_writer->serial + 1)) {
            summary.has_waw = true;
            summary.latest_waw_producer =
                std::max(summary.latest_waw_producer, m_unknown_writer->serial);
            ++m_stats.waw_hazards;
            RecordFirstConsumer(m_unknown_writer->serial, cmd);
            record_hazard_meta(*m_unknown_writer, nullptr, nullptr);
        }
        if (m_unknown_reader && !covered_by_writers_from(w.access, m_unknown_reader->serial)) {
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
        m_unknown_writer = cmd;
    } else {
        for (const PendingAccess& w : m_pending_writes) {
            GatherOverlappingEntries(w.access.range, m_trim_scratch);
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
        // Insert reads (subtracting any bytes overwritten by this command's own subsuming writes).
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
    m_stats.live_pages = m_page_buckets.size();
    m_stats.live_large_entries = m_large_entries.size();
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
        if (m_shadow_tracker) {
            if (m_oracle.CommandCount() >= m_oracle_window_commands) {
                m_oracle.Reset();
                m_shadow_tracker->Reset();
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
            ++m_stats.oracle_checked_commands;
            if (expected.has_raw && !tested.has_raw) {
                ++m_stats.oracle_missed_raw;
            }
            if (expected.has_war && !tested.has_war) {
                ++m_stats.oracle_missed_war;
            }
            if (expected.has_waw && !tested.has_waw) {
                ++m_stats.oracle_missed_waw;
            }
            if (!expected.has_raw && tested.has_raw) {
                ++m_stats.oracle_false_pos_raw;
            }
            if (!expected.has_war && tested.has_war) {
                ++m_stats.oracle_false_pos_war;
            }
            if (!expected.has_waw && tested.has_waw) {
                ++m_stats.oracle_false_pos_waw;
            }
            if (expected.latest_raw_producer != tested.latest_raw_producer ||
                expected.latest_war_producer != tested.latest_war_producer ||
                expected.latest_waw_producer != tested.latest_waw_producer) {
                ++m_stats.oracle_producer_mismatch;
            }
        } else {
            const CommandHazardSummary expected =
                m_oracle.EvaluateAndAppend(cmd, o_reads, o_writes);
            ++m_stats.oracle_checked_commands;
            if (expected.has_raw && !actual.has_raw) {
                ++m_stats.oracle_missed_raw;
            }
            if (expected.has_war && !actual.has_war) {
                ++m_stats.oracle_missed_war;
            }
            if (expected.has_waw && !actual.has_waw) {
                ++m_stats.oracle_missed_waw;
            }
            if (!expected.has_raw && actual.has_raw) {
                ++m_stats.oracle_false_pos_raw;
            }
            if (!expected.has_war && actual.has_war) {
                ++m_stats.oracle_false_pos_war;
            }
            if (!expected.has_waw && actual.has_waw) {
                ++m_stats.oracle_false_pos_waw;
            }
            if (expected.latest_raw_producer != actual.latest_raw_producer ||
                expected.latest_war_producer != actual.latest_war_producer ||
                expected.latest_waw_producer != actual.latest_waw_producer) {
                ++m_stats.oracle_producer_mismatch;
            }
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
            "  oracle check: commands %llu, missed (RAW %llu, WAR %llu, WAW %llu), "
            "false_pos (RAW %llu, WAR %llu, WAW %llu), producer_mismatch %llu\n",
            static_cast<unsigned long long>(s.oracle_checked_commands),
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
        std::snprintf(buf, sizeof(buf), "%s %s=%llu", first ? "" : ",",
                      CommandClassName(static_cast<CommandClass>(i)),
                      static_cast<unsigned long long>(s.commands_by_class[i]));
        out += buf;
        first = false;
    }
    if (first) {
        out += " none";
    }
    out += '\n';
    return out;
}

} // namespace VideoCommon::Coherence
