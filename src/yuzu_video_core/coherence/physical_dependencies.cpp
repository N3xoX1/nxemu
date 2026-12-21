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

bool IsHostCommand(CommandClass kind) noexcept {
    return kind == CommandClass::CpuWrite || kind == CommandClass::CpuReadback ||
           kind == CommandClass::Query;
}

bool IsCommandCompleted(const CommandRecord& rec, const TimelinePoint& completed) noexcept {
    if (rec.domain == ExecutionDomain::Host) {
        return rec.retention_tick != 0 &&
               completed.Get(QueueId::Graphics) >= rec.retention_tick;
    }
    if (rec.tick == 0) {
        return false;
    }
    const std::size_t q = static_cast<std::size_t>(rec.queue);
    return q < kMaxLifetimeQueues && completed.ticks[q] >= rec.tick;
}

bool UnknownDominates(const CommandRecord& later, const CommandRecord& earlier) noexcept {
    if (later.domain != earlier.domain || later.queue != earlier.queue) {
        return false;
    }
    if (later.domain == ExecutionDomain::Host) {
        if (earlier.retention_tick == 0) {
            return later.retention_tick == 0 && later.host_seq >= earlier.host_seq;
        }
        return (later.retention_tick == 0 || later.retention_tick >= earlier.retention_tick) &&
               later.host_seq >= earlier.host_seq;
    }
    if (earlier.tick == 0) {
        return later.tick == 0;
    }
    return later.tick == 0 || later.tick >= earlier.tick;
}

void InsertUnknownSentinel(std::vector<CommandRecord>& lane, const CommandRecord& cmd) {
    std::erase_if(lane, [&](const CommandRecord& existing) {
        return UnknownDominates(cmd, existing);
    });
    lane.push_back(cmd);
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

constexpr std::uint64_t MixSerial(std::uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

void PushCandidateSerial(std::vector<std::uint64_t>& seen, std::uint64_t serial) {
    if (serial != 0 && (seen.empty() || seen.back() != serial)) {
        seen.push_back(serial);
    }
}

void FinalizeDistinctSerials(std::vector<std::uint64_t>& seen, std::uint32_t& count,
                             std::uint64_t& hash) {
    count = 0;
    hash = 0;
    if (seen.empty()) {
        return;
    }
    if (seen.size() == 1) {
        count = 1;
        hash = MixSerial(seen[0]);
        return;
    }
    // Small/medium sets: L1-resident open-addressed hash table (8 KiB) avoids O(N log N) sort and
    // avoids blowing L1d cache on wide serial spans [1 .. 2.3M].
    if (seen.size() >= 8 && seen.size() <= 512) {
        constexpr std::size_t kTableSize = 1024;
        constexpr std::size_t kTableMask = kTableSize - 1;
        std::array<std::uint64_t, kTableSize> table{};
        for (const std::uint64_t serial : seen) {
            std::size_t slot = static_cast<std::size_t>(MixSerial(serial)) & kTableMask;
            while (true) {
                const std::uint64_t cur = table[slot];
                if (cur == serial) {
                    break;
                }
                if (cur == 0) {
                    table[slot] = serial;
                    ++count;
                    hash ^= MixSerial(serial);
                    break;
                }
                slot = (slot + 1) & kTableMask;
            }
        }
        return;
    }
    // Dense producer sets recur across draws. A bounded bitmap avoids sorting
    // thousands of overlapping serials. Clear only words touched by this query.
    if (seen.size() > 512) {
        const auto [low, high] = std::minmax_element(seen.begin(), seen.end());
        const std::uint64_t first = *low >> 6;
        const std::uint64_t words = (*high >> 6) - first + 1;
        if (words <= 262144) {
            thread_local std::vector<std::uint64_t> bits;
            if (bits.size() < words) {
                bits.resize(static_cast<std::size_t>(words));
            }
            for (const std::uint64_t serial : seen) {
                std::uint64_t& word = bits[(serial >> 6) - first];
                const std::uint64_t mask = std::uint64_t{1} << (serial & 63);
                if ((word & mask) == 0) {
                    word |= mask;
                    ++count;
                    hash ^= MixSerial(serial);
                }
            }
            for (const std::uint64_t serial : seen) {
                bits[(serial >> 6) - first] = 0;
            }
            return;
        }
    }
    std::sort(seen.begin(), seen.end());
    std::uint64_t prev = 0;
    for (const std::uint64_t s : seen) {
        if (s != prev) {
            prev = s;
            ++count;
            hash ^= MixSerial(s);
        }
    }
}

void RecordWarByQueue(CommandHazardSummary& summary, const CommandRecord& reader) noexcept {
    const std::size_t q = static_cast<std::size_t>(reader.queue);
    if (q < CommandHazardSummary::kTrackedQueues) {
        summary.war_queue_mask =
            static_cast<std::uint8_t>(summary.war_queue_mask | (std::uint8_t{1} << q));
        summary.latest_war_by_queue[q] =
            std::max(summary.latest_war_by_queue[q], reader.serial);
    }
}

// Only spans with the same affine physical -> device translation can share
// an alias test. Different device bases can still represent the same mapping.
bool SameAliasMapping(const PhysicalAccess& a, const PhysicalAccess& b) noexcept {
    const ResourceRef& x = a.resource;
    const ResourceRef& y = b.resource;
    return x.domain == y.domain && x.id == y.id &&
           ((x.device_addr == 0 && y.device_addr == 0) ||
            (x.device_addr && y.device_addr &&
             x.device_addr - a.range.begin == y.device_addr - b.range.begin));
}

void AppendSerials(std::vector<std::uint64_t>& out, const std::vector<std::uint64_t>& serials) {
    out.insert(out.end(), serials.begin(), serials.end());
}

bool SameResourceAndSubresourceCovers(const PhysicalAccess& newer,
                                      const PhysicalAccess& older) noexcept {
    if (newer.resource.domain != older.resource.domain || newer.resource.id != older.resource.id ||
        newer.resource.address_space != older.resource.address_space) {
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
    if (newer.resource.domain == ResourceDomain::Image && newer.resource.id != 0) {
        return newer.subresource.Covers(older.subresource);
    }
    if (newer.resource.domain == ResourceDomain::Image && newer.subresource.HasBounds()) {
        return false;
    }
    return true;
}

std::atomic<std::uint64_t> g_next_tracker_instance_id{1};

} // namespace

struct TlsRecorderState {
    static constexpr std::size_t kTlsSpanCacheSize = 512;
    static constexpr std::size_t kInlineSpans = 4;

    static void AppendUnknownAccess(
        std::vector<PhysicalDependencyTracker::PendingAccess>& reads,
        std::vector<PhysicalDependencyTracker::PendingAccess>& writes,
        AccessIntent intent, AccessStage stage, ResourceRef resource) {
        PhysicalDependencyTracker::PendingAccess unk{};
        unk.access.stage = stage;
        unk.access.resource = resource;
        unk.unknown = true;
        const auto has_unknown =
            [&](const std::vector<PhysicalDependencyTracker::PendingAccess>& list) noexcept {
                for (const PhysicalDependencyTracker::PendingAccess& existing : list) {
                    if (existing.unknown && existing.access.stage == stage &&
                        existing.access.resource == resource) {
                        return true;
                    }
                }
                return false;
            };
        if ((intent == AccessIntent::Read || intent == AccessIntent::ReadWrite) &&
            !has_unknown(reads)) {
            unk.access.intent = AccessIntent::Read;
            reads.push_back(unk);
        }
        if ((intent == AccessIntent::Write || intent == AccessIntent::ReadWrite) &&
            !has_unknown(writes)) {
            unk.access.intent = AccessIntent::Write;
            writes.push_back(unk);
        }
    }

    struct LocalRecording {
        CommandRecord command{};
        std::vector<PhysicalDependencyTracker::PendingAccess> reads;
        std::vector<PhysicalDependencyTracker::PendingAccess> writes;
        std::uint64_t start_epoch = 0;
        std::uint64_t min_resource_mapping_gen = 0;
        bool tentative = false;
        bool interleaved = false;
        bool stale_at_begin = false;
    };

    struct TrackerSlot {
        std::uint64_t tracker_id = 0;
        std::uint64_t reset_epoch = 0;
        std::vector<LocalRecording> stack;
        std::vector<LocalRecording> pool;
    };

    struct TlsCachedTranslation {
        std::uint64_t tracker_id = 0;
        std::uint64_t reset_epoch = 0;
        const void* translator = nullptr;
        std::uint64_t address_space = 0;
        std::uint64_t device_addr = 0;
        std::uint64_t size = 0;
        std::uint64_t mapping_gen = 0;
        std::uint32_t span_count = 0;
        bool all_mapped = false;
        std::array<PhysicalDependencyTracker::CachedSpan, kInlineSpans> inline_spans{};
        std::vector<PhysicalDependencyTracker::CachedSpan> overflow_spans;
    };

    std::vector<TrackerSlot> slots;
    std::unique_ptr<std::array<TlsCachedTranslation, kTlsSpanCacheSize>> span_cache;

    TrackerSlot* FindSlot(std::uint64_t tracker_id, std::uint64_t reset_epoch) noexcept {
        for (TrackerSlot& s : slots) {
            if (s.tracker_id == tracker_id) {
                if (s.reset_epoch != reset_epoch) {
                    while (!s.stack.empty()) {
                        Recycle(s, std::move(s.stack.back()));
                        s.stack.pop_back();
                    }
                    s.reset_epoch = reset_epoch;
                }
                return &s;
            }
        }
        return nullptr;
    }

    TrackerSlot& GetOrCreateSlot(std::uint64_t tracker_id, std::uint64_t reset_epoch) {
        if (TrackerSlot* existing = FindSlot(tracker_id, reset_epoch)) {
            return *existing;
        }
        for (TrackerSlot& s : slots) {
            if (s.stack.empty()) {
                s.tracker_id = tracker_id;
                s.reset_epoch = reset_epoch;
                return s;
            }
        }
        TrackerSlot& s = slots.emplace_back();
        s.tracker_id = tracker_id;
        s.reset_epoch = reset_epoch;
        return s;
    }

    static LocalRecording AcquireFrame(TrackerSlot& slot) {
        if (!slot.pool.empty()) {
            LocalRecording rec = std::move(slot.pool.back());
            slot.pool.pop_back();
            rec.command = {};
            rec.reads.clear();
            rec.writes.clear();
            rec.start_epoch = 0;
            rec.min_resource_mapping_gen = 0;
            rec.tentative = false;
            rec.interleaved = false;
            rec.stale_at_begin = false;
            return rec;
        }
        return LocalRecording{};
    }

    static void Recycle(TrackerSlot& slot, LocalRecording&& rec) {
        rec.reads.clear();
        rec.writes.clear();
        if (rec.reads.capacity() > 4096) {
            std::vector<PhysicalDependencyTracker::PendingAccess>{}.swap(rec.reads);
        }
        if (rec.writes.capacity() > 4096) {
            std::vector<PhysicalDependencyTracker::PendingAccess>{}.swap(rec.writes);
        }
        if (slot.pool.size() < 2) {
            slot.pool.push_back(std::move(rec));
        }
    }

    std::array<TlsCachedTranslation, kTlsSpanCacheSize>& SpanCache() {
        if (!span_cache) {
            span_cache = std::make_unique<std::array<TlsCachedTranslation, kTlsSpanCacheSize>>();
        }
        return *span_cache;
    }

    static void EmitCachedSpans(LocalRecording& frame,
                                std::span<const PhysicalDependencyTracker::CachedSpan> spans,
                                AccessIntent intent, AccessStage stage,
                                const ResourceRef& resource, const ImageSubresource& subresource,
                                WriteCertainty write_certainty,
                                std::uint64_t latest_mapping_gen) {
        for (const PhysicalDependencyTracker::CachedSpan& sp : spans) {
            ResourceRef ref = resource;
            ref.device_addr = sp.dev_base;
            AppendPhysicalAccess(frame,
                                 PhysicalAccess{
                                     .range = sp.phys,
                                     .intent = intent,
                                     .stage = stage,
                                     .resource = ref,
                                     .subresource = subresource,
                                     .write_certainty = write_certainty,
                                 },
                                 latest_mapping_gen);
        }
    }

    static std::size_t SpanCacheIndex(std::uint64_t device_addr, std::uint64_t size) noexcept {
        return static_cast<std::size_t>(
            ((device_addr >> PhysicalDependencyTracker::kPageBits) * 0x9e3779b97f4a7c15ull ^
             (size * 0xbf58476d1ce4e5b9ull)) &
            (kTlsSpanCacheSize - 1));
    }

    static void AppendPhysicalAccess(LocalRecording& frame, const PhysicalAccess& access,
                                     std::uint64_t latest_mapping_gen) {
        if (!access.range.Valid() || (access.resource.mapping_gen != 0 &&
                                      access.resource.mapping_gen < latest_mapping_gen)) {
            TlsRecorderState::AppendUnknownAccess(frame.reads, frame.writes, access.intent,
                                                  access.stage, access.resource);
            return;
        }
        if (access.resource.mapping_gen != 0 &&
            (frame.min_resource_mapping_gen == 0 ||
             access.resource.mapping_gen < frame.min_resource_mapping_gen)) {
            frame.min_resource_mapping_gen = access.resource.mapping_gen;
        }
        const auto push_unique = [](std::vector<PhysicalDependencyTracker::PendingAccess>& list,
                                    const PhysicalAccess& acc) {
            if (list.size() <= 16) {
                for (PhysicalDependencyTracker::PendingAccess& existing : list) {
                    if (!existing.unknown && existing.access.range == acc.range &&
                        existing.access.stage == acc.stage &&
                        existing.access.resource == acc.resource &&
                        existing.access.subresource == acc.subresource) {
                        if (acc.write_certainty == WriteCertainty::ProvenFull) {
                            existing.access.write_certainty = WriteCertainty::ProvenFull;
                        }
                        return;
                    }
                }
            }
            list.push_back(PhysicalDependencyTracker::PendingAccess{acc, false});
        };
        if (access.intent == AccessIntent::Read || access.intent == AccessIntent::ReadWrite) {
            PhysicalAccess read_copy = access;
            read_copy.intent = AccessIntent::Read;
            push_unique(frame.reads, read_copy);
        }
        if (access.intent == AccessIntent::Write || access.intent == AccessIntent::ReadWrite) {
            PhysicalAccess write_copy = access;
            write_copy.intent = AccessIntent::Write;
            push_unique(frame.writes, write_copy);
        }
    }
};

namespace {

TlsRecorderState* GetTlsRecorder(bool create) {
    thread_local std::unique_ptr<TlsRecorderState> state;
    if (!state && create) {
        state = std::make_unique<TlsRecorderState>();
    }
    return state.get();
}

} // namespace

PhysicalDependencyTracker::PhysicalDependencyTracker()
    : m_instance_id(g_next_tracker_instance_id.fetch_add(1, std::memory_order_relaxed)) {}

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
    if (writer.write_certainty != WriteCertainty::ProvenFull) {
        return false;
    }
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

void OrderedReferenceOracle::PruneCompleted(const TimelinePoint& completed) {
    // Preserve overwrite history. Removing a completed command could resurrect a
    // producer on another queue that was already superseded before completion.
    for (RecordedCommand& cmd : m_commands) {
        if (IsCommandCompleted(cmd.info, completed)) {
            cmd.completed = true;
        }
    }
}

void OrderedReferenceOracle::PruneHostCompleted(std::uint64_t completed_host_seq) {
    for (RecordedCommand& cmd : m_commands) {
        if (cmd.info.domain == ExecutionDomain::Host && cmd.info.host_seq != 0 &&
            cmd.info.host_seq <= completed_host_seq) {
            cmd.completed = true;
        }
    }
}

bool OrderedReferenceOracle::IncludesProducers(std::span<const std::uint64_t> raw,
                                               std::span<const std::uint64_t> waw,
                                               std::uint64_t offset) {
    if (m_raw.empty() && m_waw.empty()) {
        return true;
    }
    m_membership.assign(m_commands.size() + 1, 0);
    const auto includes = [&](std::span<const std::uint64_t> actual,
                              std::span<const std::uint64_t> expected, std::uint8_t bit) {
        if (expected.empty()) {
            return true;
        }
        for (const std::uint64_t serial : actual) {
            if (serial > offset && serial - offset < m_membership.size()) {
                m_membership[serial - offset] |= bit;
            }
        }
        return std::all_of(expected.begin(), expected.end(), [&](std::uint64_t serial) {
            return serial < m_membership.size() && (m_membership[serial] & bit) != 0;
        });
    };
    return includes(raw, m_raw, 1) && includes(waw, m_waw, 2);
}

bool OrderedReferenceOracle::ProducersSubsetOfExpected(std::span<const std::uint64_t> raw,
                                                       std::span<const std::uint64_t> waw,
                                                       std::uint64_t offset) {
    m_membership.assign(m_commands.size() + 1, 0);
    for (const std::uint64_t serial : m_raw) {
        if (serial < m_membership.size()) {
            m_membership[serial] |= 1;
        }
    }
    for (const std::uint64_t serial : m_waw) {
        if (serial < m_membership.size()) {
            m_membership[serial] |= 2;
        }
    }
    const auto all_in = [&](std::span<const std::uint64_t> actual, std::uint8_t bit) {
        for (const std::uint64_t serial : actual) {
            if (serial <= offset || serial - offset >= m_membership.size() ||
                (m_membership[serial - offset] & bit) == 0) {
                return false;
            }
        }
        return true;
    };
    return all_in(raw, 1) && all_in(waw, 2);
}

CommandHazardSummary OrderedReferenceOracle::EvaluateAndAppend(
    const CommandRecord& cmd, std::span<const RecordedAccess> reads,
    std::span<const RecordedAccess> writes) {
    m_raw.clear();
    m_waw.clear();
    CommandHazardSummary summary{};
    summary.serial = cmd.serial;
    summary.has_host_dependency = IsHostCommand(cmd.kind);

    const auto observe = [&](const CommandRecord& previous, const RecordedAccess& a,
                             const RecordedAccess& b) {
        summary.has_host_dependency |= IsHostCommand(previous.kind);
        if (a.unknown || b.unknown) {
            summary.has_unknown = true;
            return;
        }
        summary.has_cross_tick |= previous.tick != cmd.tick;
        summary.has_cross_queue |= previous.queue != cmd.queue;
        const ResourceRef& x = a.access.resource;
        const ResourceRef& y = b.access.resource;
        if (x.domain != ResourceDomain::Raw && y.domain != ResourceDomain::Raw) {
            summary.has_alias |= x.domain != y.domain || (x.id && y.id && x.id != y.id);
        }
        if (x.device_addr && y.device_addr) {
            summary.has_alias |= x.device_addr - a.access.range.begin !=
                                 y.device_addr - b.access.range.begin;
        }
    };

    // Canonical liveness: computes the surviving byte intervals of a prior access `a` (at index
    // `cmd_idx`, `is_read` true if it was a read so same-command writes also subsume it) that were
    // not overwritten by any subsequent proven full subsuming write (or same-queue partial
    // supersession for an older partial write).
    const auto compute_live_intervals = [&](std::size_t cmd_idx, const RecordedAccess& a,
                                            bool is_read,
                                            std::vector<PhysicalInterval>& out) -> bool {
        out.clear();
        const std::size_t start_k = is_read ? cmd_idx : cmd_idx + 1;
        if (a.unknown) {
            for (std::size_t k = cmd_idx + 1; k < m_commands.size(); ++k) {
                if (!UnknownDominates(m_commands[k].info, m_commands[cmd_idx].info)) {
                    continue;
                }
                const std::vector<RecordedAccess>& list =
                    is_read ? m_commands[k].reads : m_commands[k].writes;
                for (const RecordedAccess& later : list) {
                    if (later.unknown) {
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
            if (is_read && k > cmd_idx &&
                m_commands[k].info.domain == m_commands[cmd_idx].info.domain &&
                m_commands[k].info.queue == m_commands[cmd_idx].info.queue &&
                !m_commands[k].info.ordering_uncertain &&
                !m_commands[cmd_idx].info.ordering_uncertain) {
                for (const RecordedAccess& later : m_commands[k].reads) {
                    if (!later.unknown && SameResourceAndSubresourceCovers(later.access, a.access)) {
                        SubtractInterval(out, later.access.range);
                    }
                }
            }
            for (const RecordedAccess& lw : m_commands[k].writes) {
                if (lw.unknown) {
                    continue;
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
    // byte NOT already overwritten by a newer proven full subsuming write.
    const auto unknown_visible_to = [&](std::size_t cmd_idx, bool is_read,
                                        const RecordedAccess& query) -> bool {
        const std::size_t start_k = is_read ? cmd_idx : cmd_idx + 1;
        if (query.unknown) {
            return true;
        }
        if (!query.access.range.Valid()) {
            return false;
        }
        std::vector<PhysicalInterval> uncovered;
        uncovered.push_back(query.access.range);
        std::vector<PhysicalInterval> surviving;
        for (std::size_t k = start_k; k < m_commands.size() && !uncovered.empty(); ++k) {
            if (m_commands[k].completed) {
                continue;
            }
            for (const RecordedAccess& lw : m_commands[k].writes) {
                if (lw.unknown) {
                    continue;
                }
                // A completed overwrite can leave a hole in a still-pending
                // writer on another queue. Only its surviving bytes count.
                if (WriteSubsumes(lw.access, query.access) &&
                    AnyOverlaps(uncovered, lw.access.range) &&
                    compute_live_intervals(k, lw, false, surviving)) {
                    for (const PhysicalInterval span : surviving) {
                        SubtractInterval(uncovered, span);
                    }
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

    // Walk newest-to-oldest across all prior commands to capture the complete set of live RAW and
    // WAW producers as well as the latest live WAR reader per queue.
    for (std::size_t j = m_commands.size(); j-- > 0;) {
        const RecordedCommand& prev = m_commands[j];
        if (prev.completed) {
            continue;
        }
        const auto needs_meta_from_prev = [&]() noexcept -> bool {
            return (!summary.has_host_dependency && IsHostCommand(prev.info.kind)) ||
                   (!summary.has_cross_tick && prev.info.tick != cmd.tick) ||
                   (!summary.has_cross_queue && prev.info.queue != cmd.queue) ||
                   !summary.has_alias;
        };
        const bool need_raw = !reads.empty();
        const bool need_waw = !writes.empty();
        const std::size_t prev_q = static_cast<std::size_t>(prev.info.queue);
        const bool need_war =
            !writes.empty() &&
            (prev_q >= CommandHazardSummary::kTrackedQueues ||
             summary.latest_war_by_queue[prev_q] == 0 || needs_meta_from_prev());
        if (!need_raw && !need_waw && !need_war) {
            continue;
        }
        // Check prior Writes against current Reads (RAW) and current Writes (WAW).
        if (need_raw || need_waw) {
            bool hit_raw_this_cmd = false;
            bool hit_waw_this_cmd = false;
            for (const RecordedAccess& pw : prev.writes) {
                const bool need_meta = needs_meta_from_prev();
                const bool check_r =
                    need_raw && (!hit_raw_this_cmd || need_meta) && may_overlap_reads(pw);
                const bool check_w =
                    need_waw && (!hit_waw_this_cmd || need_meta) && may_overlap_writes(pw);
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
                            observe(prev.info, pw, r);
                            if (!hit_raw_this_cmd) {
                                hit_raw_this_cmd = true;
                                summary.has_raw = true;
                                summary.latest_raw_producer =
                                    std::max(summary.latest_raw_producer, prev.info.serial);
                                m_raw.push_back(prev.info.serial);
                                ++summary.raw_producer_count;
                                summary.raw_producer_hash ^= MixSerial(prev.info.serial);
                            }
                            if (!needs_meta_from_prev()) {
                                break;
                            }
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
                            observe(prev.info, pw, w);
                            if (!hit_waw_this_cmd) {
                                hit_waw_this_cmd = true;
                                summary.has_waw = true;
                                summary.latest_waw_producer =
                                    std::max(summary.latest_waw_producer, prev.info.serial);
                                m_waw.push_back(prev.info.serial);
                                ++summary.waw_producer_count;
                                summary.waw_producer_hash ^= MixSerial(prev.info.serial);
                            }
                            if (!needs_meta_from_prev()) {
                                break;
                            }
                        }
                    }
                }
                if ((!need_raw || hit_raw_this_cmd) && (!need_waw || hit_waw_this_cmd) &&
                    !needs_meta_from_prev()) {
                    break;
                }
            }
        }
        // Check prior Reads against current Writes (WAR), keeping the latest live reader per queue.
        if (need_war) {
            for (const RecordedAccess& pr : prev.reads) {
                if (prev_q < CommandHazardSummary::kTrackedQueues &&
                    summary.latest_war_by_queue[prev_q] != 0 && !needs_meta_from_prev()) {
                    break;
                }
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
                        observe(prev.info, pr, w);
                        summary.has_war = true;
                        summary.latest_war_producer =
                            std::max(summary.latest_war_producer, prev.info.serial);
                        RecordWarByQueue(summary, prev.info);
                        if (!needs_meta_from_prev()) {
                            break;
                        }
                    }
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
    m_next_host_seq = 0;
    m_latest_full_write_serial = 0;
    m_pass_counter = 1;
    m_pass_counter_atomic.store(1, std::memory_order_release);
    m_query_epoch = 0;
    m_latest_mapping_gen = 0;
    m_latest_mapping_gen_atomic.store(0, std::memory_order_release);
    m_graphics_completed = 0;
    m_reset_epoch.fetch_add(1, std::memory_order_release);
    m_recorder_state.store(0, std::memory_order_release);
    m_pending_reads.clear();
    m_pending_writes.clear();
    ClearIndexedEntries();
    for (std::vector<CommandRecord>& lane : m_unknown_readers) {
        lane.clear();
    }
    for (std::vector<CommandRecord>& lane : m_unknown_writers) {
        lane.clear();
    }
    m_unknown_writer_serials.clear();
    m_writers.clear();
    m_unconsumed_possible_writers.clear();
    m_last_command = {};
    m_pending_memory_access = false;
    m_retired_versions.clear();
    m_resource_life.clear();
    m_pending_retirements.clear();
    m_oracle_window_start_serial = 1;
    m_oracle.Reset();
    if (m_shadow_tracker) {
        m_shadow_tracker->Reset();
    }
    m_frame_counter = 0;
    m_frame_samples.clear();
    m_stats = {};
}

void PhysicalDependencyTracker::ClearIndexedEntries() {
    m_entries.clear();
    m_free_entries.clear();
    m_partial_groups.clear();
    m_free_partial_groups.clear();
    m_compressed_group_count = 0;
    m_compressed_host_group_count = 0;
    m_live_host_writer_serials = 0;
    m_live_host_reader_serials = 0;
    for (TickIndex& index : m_entries_by_tick) {
        index.clear();
    }
    m_live_entry_count = 0;
    m_write_index.Clear();
    m_partial_write_index.Clear();
    m_read_index.Clear();
    m_live_writer_serials.clear();
    for (std::map<std::uint64_t, LiveSerialRef>& m : m_live_reader_serials_by_lane) {
        m.clear();
    }
}

void PhysicalDependencyTracker::IncrementSerialRef(
    std::map<std::uint64_t, LiveSerialRef>& serial_map, const CommandRecord& cmd, bool is_writer) {
    bool inserted = false;
    if (!serial_map.empty() && serial_map.rbegin()->first == cmd.serial) {
        ++serial_map.rbegin()->second.count;
    } else if (serial_map.empty() || serial_map.rbegin()->first < cmd.serial) {
        serial_map.emplace_hint(serial_map.end(), cmd.serial,
                                LiveSerialRef{.tick = cmd.tick,
                                              .host_seq = cmd.host_seq,
                                              .retention_tick = cmd.retention_tick,
                                              .count = 1u,
                                              .pass_id = cmd.pass_id,
                                              .kind = cmd.kind,
                                              .domain = cmd.domain,
                                              .queue = cmd.queue});
        inserted = true;
    } else {
        const std::map<std::uint64_t, LiveSerialRef>::iterator sit = serial_map.find(cmd.serial);
        if (sit == serial_map.end()) {
            serial_map.emplace(cmd.serial, LiveSerialRef{.tick = cmd.tick,
                                                         .host_seq = cmd.host_seq,
                                                         .retention_tick = cmd.retention_tick,
                                                         .count = 1u,
                                                         .pass_id = cmd.pass_id,
                                                         .kind = cmd.kind,
                                                         .domain = cmd.domain,
                                                         .queue = cmd.queue});
            inserted = true;
        } else {
            ++sit->second.count;
        }
    }
    if (inserted && IsHostCommand(cmd.kind)) {
        if (is_writer) {
            ++m_live_host_writer_serials;
        } else {
            ++m_live_host_reader_serials;
        }
    }
}

void PhysicalDependencyTracker::DecrementSerialRef(
    std::map<std::uint64_t, LiveSerialRef>& serial_map, std::uint64_t serial, bool is_writer) {
    const std::map<std::uint64_t, LiveSerialRef>::iterator sit = serial_map.find(serial);
    if (sit != serial_map.end()) {
        if (sit->second.count <= 1) {
            if (IsHostCommand(sit->second.kind)) {
                if (is_writer && m_live_host_writer_serials > 0) {
                    --m_live_host_writer_serials;
                } else if (!is_writer && m_live_host_reader_serials > 0) {
                    --m_live_host_reader_serials;
                }
            }
            serial_map.erase(sit);
        } else {
            --sit->second.count;
        }
    }
}

bool PhysicalDependencyTracker::HasAnyLiveHostWriterLocked() const noexcept {
    if (m_live_host_writer_serials != 0 || m_compressed_host_group_count != 0 ||
        !m_unknown_writers[kHostLane].empty()) {
        return true;
    }
    for (std::size_t l = 0; l < CommandHazardSummary::kTrackedQueues; ++l) {
        for (const CommandRecord& uw : m_unknown_writers[l]) {
            if (IsHostCommand(uw.kind)) {
                return true;
            }
        }
    }
    return false;
}

bool PhysicalDependencyTracker::HasAnyLiveHostReaderLocked() const noexcept {
    if (m_live_host_reader_serials != 0 || !m_unknown_readers[kHostLane].empty()) {
        return true;
    }
    for (std::size_t l = 0; l < CommandHazardSummary::kTrackedQueues; ++l) {
        for (const CommandRecord& ur : m_unknown_readers[l]) {
            if (IsHostCommand(ur.kind)) {
                return true;
            }
        }
    }
    return false;
}

std::uint32_t PhysicalDependencyTracker::AllocPartialGroup() {
    if (!m_free_partial_groups.empty()) {
        const std::uint32_t gid = m_free_partial_groups.back();
        m_free_partial_groups.pop_back();
        m_partial_groups[gid] = PartialGroup{};
        return gid;
    }
    const std::uint32_t gid = static_cast<std::uint32_t>(m_partial_groups.size());
    m_partial_groups.emplace_back();
    return gid;
}

void PhysicalDependencyTracker::FreePartialGroup(std::uint32_t group_id) {
    if (group_id == kNoGroup || group_id >= m_partial_groups.size()) {
        return;
    }
    PartialGroup& g = m_partial_groups[group_id];
    if (g.compressed && m_compressed_group_count > 0) {
        --m_compressed_group_count;
    }
    if (g.compressed && g.compressed_has_host && m_compressed_host_group_count > 0) {
        --m_compressed_host_group_count;
    }
    g = PartialGroup{};
    m_free_partial_groups.push_back(group_id);
}

void PhysicalDependencyTracker::RefreshPartialGroupSummary(PartialGroup& g) {
    g.serials.clear();
    g.serials.reserve(g.members.size());
    g.distinct_hash = 0;
    g.any_host = false;
    g.mixed_tick = false;
    g.mixed_pass = false;
    g.sample_tick = 0;
    g.sample_pass = 0;
    bool have_sample = false;
    if (g.compressed) {
        g.any_host = g.compressed_has_host;
        g.sample_tick = g.compressed_sample_tick;
        g.sample_pass = g.compressed_sample_pass;
        g.mixed_tick = g.compressed_mixed_tick;
        g.mixed_pass = g.compressed_mixed_pass;
        have_sample = true;
    }
    g.first_unconsumed = static_cast<std::uint32_t>(g.members.size());
    std::uint64_t prev_serial = 0;
    std::uint32_t distinct = 0;
    for (std::size_t i = 0; i < g.members.size(); ++i) {
        const PartialMember& m = g.members[i];
        g.serials.push_back(m.serial);
        if (i == 0 || m.serial != prev_serial) {
            ++distinct;
            g.distinct_hash ^= MixSerial(m.serial);
            prev_serial = m.serial;
        }
        g.any_host |= IsHostCommand(m.kind);
        if (!have_sample) {
            g.sample_tick = m.tick;
            g.sample_pass = m.pass_id;
            have_sample = true;
        } else {
            g.mixed_tick |= (m.tick != g.sample_tick);
            g.mixed_pass |= (m.pass_id != g.sample_pass);
        }
        if (m.unconsumed && g.first_unconsumed == g.members.size()) {
            g.first_unconsumed = static_cast<std::uint32_t>(i);
        }
    }
    g.distinct_count = distinct;
}

std::uint64_t PhysicalDependencyTracker::EntryIndexedTickLocked(const LiveEntry& e) const noexcept {
    if (e.group_id != kNoGroup) {
        return m_partial_groups[e.group_id].indexed_tick;
    }
    return RetentionTickForCommand(e.cmd);
}

void PhysicalDependencyTracker::UnlinkTickLocked(std::uint32_t id, QueueId queue,
                                                 std::uint64_t tick) {
    const std::size_t q_idx = static_cast<std::size_t>(queue);
    if (!m_prune_on_complete.load(std::memory_order_relaxed) || tick == 0 ||
        q_idx >= kMaxLifetimeQueues) {
        return;
    }
    TickIndex& index = m_entries_by_tick[q_idx];
    const TickIndex::iterator it = index.find(tick);
    if (it == index.end()) {
        return;
    }
    std::vector<std::uint32_t>& ids = it->second;
    const std::uint32_t slot = m_entries[id].tick_slot;
    if (slot < ids.size() && ids[slot] == id) {
        ids[slot] = ids.back();
        m_entries[ids[slot]].tick_slot = slot;
        ids.pop_back();
        if (ids.empty()) {
            index.erase(it);
        }
    }
}

void PhysicalDependencyTracker::MarkEntryDirty(std::uint32_t entry_id) {
    const LiveEntry& e = m_entries[entry_id];
    if (e.tier != SpatialTier::Page) {
        return;
    }
    SpatialIndex& idx = IndexForAccess(e.access);
    const std::uint64_t first_p = e.access.range.begin >> kPageBits;
    const std::uint64_t last_p = (e.access.range.end - 1) >> kPageBits;
    constexpr std::uint64_t kPagesPerSuperShift = kSuperBits - kPageBits;
    std::uint64_t cur_chunk_key = std::numeric_limits<std::uint64_t>::max();
    std::map<std::uint64_t, PageChunk>::iterator chunk_it = idx.page_chunks.end();
    for (std::uint64_t p = first_p; p <= last_p; ++p) {
        const std::uint64_t ck = p >> kPagesPerSuperShift;
        if (ck != cur_chunk_key) {
            cur_chunk_key = ck;
            chunk_it = idx.page_chunks.find(ck);
        }
        if (chunk_it == idx.page_chunks.end()) {
            continue;
        }
        chunk_it->second.summary_dirty = true;
        if (PageBucket* pb = chunk_it->second.FindPage(p)) {
            pb->flags = PageBucket::kDirty;
        }
    }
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
    e.unconsumed = (access.intent == AccessIntent::Write);
    e.group_id = kNoGroup;
    if (access.intent == AccessIntent::Write &&
        access.write_certainty == WriteCertainty::ProvenFull &&
        cmd.serial > m_latest_full_write_serial) {
        m_latest_full_write_serial = cmd.serial;
    }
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
    const bool is_writer = access.intent == AccessIntent::Write;
    std::map<std::uint64_t, LiveSerialRef>& serial_map =
        is_writer ? m_live_writer_serials : m_live_reader_serials_by_lane[LaneForCommand(cmd)];
    IncrementSerialRef(serial_map, cmd, is_writer);
    if (m_prune_on_complete.load(std::memory_order_relaxed)) {
        IndexTick(id, RetentionQueueForCommand(cmd), RetentionTickForCommand(cmd));
    }
    IndexEntry(id);
    return id;
}

std::uint32_t PhysicalDependencyTracker::AllocEntryWithGroup(const PhysicalAccess& access,
                                                             const CommandRecord& cmd,
                                                             const PartialGroup& group) {
    std::uint32_t id = 0;
    if (!m_free_entries.empty()) {
        id = m_free_entries.back();
        m_free_entries.pop_back();
    } else {
        id = static_cast<std::uint32_t>(m_entries.size());
        m_entries.emplace_back();
    }
    const std::uint32_t gid = AllocPartialGroup();
    PartialGroup& dst = m_partial_groups[gid];
    dst = group;
    if (dst.compressed) {
        ++m_compressed_group_count;
        if (dst.compressed_has_host) {
            ++m_compressed_host_group_count;
        }
    }
    std::uint64_t min_tick = 0;
    bool any_unconsumed = false;
    for (const PartialMember& m : dst.members) {
        CommandRecord mrec = cmd;
        mrec.serial = m.serial;
        mrec.tick = m.tick;
        mrec.host_seq = m.host_seq;
        mrec.retention_tick = m.retention_tick;
        mrec.pass_id = m.pass_id;
        mrec.kind = m.kind;
        IncrementSerialRef(m_live_writer_serials, mrec, true);
        any_unconsumed |= m.unconsumed;
        const std::uint64_t rt = RetentionTickForCommand(mrec);
        if (rt != 0 && (min_tick == 0 || rt < min_tick)) {
            min_tick = rt;
        }
    }
    if (dst.compressed && !dst.compressed_indefinite_tick && dst.compressed_max_tick != 0 &&
        (min_tick == 0 || dst.compressed_max_tick < min_tick)) {
        min_tick = dst.compressed_max_tick;
    }
    dst.indexed_tick = min_tick;

    LiveEntry& e = m_entries[id];
    e.access = access;
    e.cmd = cmd;
    e.last_seen_query = 0;
    e.active = true;
    e.unconsumed = any_unconsumed;
    e.group_id = gid;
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
    if (m_prune_on_complete.load(std::memory_order_relaxed)) {
        IndexTick(id, RetentionQueueForCommand(cmd), dst.indexed_tick);
    }
    IndexEntry(id);
    return id;
}

void PhysicalDependencyTracker::FreeEntry(std::uint32_t entry_id) {
    LiveEntry& e = m_entries[entry_id];
    if (!e.active) {
        return;
    }
    const bool is_writer = e.access.intent == AccessIntent::Write;
    std::map<std::uint64_t, LiveSerialRef>& serial_map =
        is_writer ? m_live_writer_serials : m_live_reader_serials_by_lane[LaneForCommand(e.cmd)];
    if (e.group_id != kNoGroup) {
        const PartialGroup& g = m_partial_groups[e.group_id];
        for (const PartialMember& m : g.members) {
            DecrementSerialRef(serial_map, m.serial, is_writer);
        }
    } else {
        DecrementSerialRef(serial_map, e.cmd.serial, is_writer);
    }
    // Remove the handle before recycling it. A bucket contains exactly its
    // live slots, even across repeated partial overwrites in a single tick.
    UnlinkTickLocked(entry_id, RetentionQueueForCommand(e.cmd), EntryIndexedTickLocked(e));
    if (e.group_id != kNoGroup) {
        FreePartialGroup(e.group_id);
        e.group_id = kNoGroup;
    }
    UnindexEntry(entry_id);
    e.active = false;
    m_free_entries.push_back(entry_id);
    --m_live_entry_count;
}

void PhysicalDependencyTracker::IndexEntry(std::uint32_t entry_id) {
    const LiveEntry& e = m_entries[entry_id];
    SpatialIndex& idx = IndexForAccess(e.access);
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
        std::uint64_t cur_chunk_key = std::numeric_limits<std::uint64_t>::max();
        PageChunk* cur_chunk = nullptr;
        for (std::uint64_t p = first_p; p <= last_p; ++p) {
            const std::uint64_t ck = p >> kPagesPerSuperShift;
            if (cur_chunk == nullptr || ck != cur_chunk_key) {
                cur_chunk_key = ck;
                cur_chunk = &idx.page_chunks[ck];
            }
            bool created = false;
            PageBucket& pb = cur_chunk->GetOrCreatePage(p, created);
            if (created) {
                ++idx.page_count;
            }
            pb.entries.push_back(entry_id);
            const std::uint64_t end = std::min(kPageSize, e.access.range.end - (p << kPageBits));
            pb.end_offset = std::max(pb.end_offset, static_cast<std::uint16_t>(end));
            pb.flags = PageBucket::kDirty;
            cur_chunk->summary_dirty = true;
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
    SpatialIndex& idx = IndexForAccess(e.access);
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
        std::uint64_t cur_chunk_key = std::numeric_limits<std::uint64_t>::max();
        std::map<std::uint64_t, PageChunk>::iterator chunk_it = idx.page_chunks.end();
        for (std::uint64_t p = first_p; p <= last_p; ++p) {
            const std::uint64_t ck = p >> kPagesPerSuperShift;
            if (ck != cur_chunk_key) {
                cur_chunk_key = ck;
                chunk_it = idx.page_chunks.find(ck);
            }
            if (chunk_it == idx.page_chunks.end()) {
                continue;
            }
            PageChunk& chunk = chunk_it->second;
            PageBucket* pb = chunk.FindPage(p);
            if (pb == nullptr) {
                continue;
            }
            std::vector<std::uint32_t>& vec = pb->entries;
            const std::vector<std::uint32_t>::iterator it =
                std::find(vec.begin(), vec.end(), entry_id);
            if (it != vec.end()) {
                *it = vec.back();
                vec.pop_back();
            }
            pb->flags = PageBucket::kDirty;
            chunk.summary_dirty = true;
            if (vec.empty()) {
                chunk.ErasePage(p);
                --idx.page_count;
            }
            if (chunk.Empty()) {
                idx.page_chunks.erase(chunk_it);
                chunk_it = idx.page_chunks.end();
                cur_chunk_key = std::numeric_limits<std::uint64_t>::max();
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

void PhysicalDependencyTracker::RefreshPageBucketSummary(PageBucket& pb) {
    std::uint16_t flags = 0;
    std::uint64_t max_serial = 0;
    std::uint32_t latest_id = 0;
    pb.serials.clear();
    const LiveEntry& first = m_entries[pb.entries.front()];
    const bool track_serials = first.access.intent == AccessIntent::Write;
    for (const std::uint32_t id : pb.entries) {
        const LiveEntry& e = m_entries[id];
        if (!e.active) {
            continue;
        }
        if (e.access.resource.domain == ResourceDomain::Image) {
            flags |= PageBucket::kHasImage;
        }
        if ((flags & PageBucket::kHasUnconsumed) == 0 && e.unconsumed) {
            flags |= PageBucket::kHasUnconsumed;
        }
        if (IsHostCommand(e.cmd.kind)) {
            flags |= PageBucket::kHasHost;
        }
        if (e.cmd.serial > max_serial) {
            max_serial = e.cmd.serial;
            latest_id = id;
        }
        if (e.cmd.queue != first.cmd.queue || !SameAliasMapping(first.access, e.access)) {
            flags |= PageBucket::kMultiResource;
        }
        if (e.cmd.tick != first.cmd.tick) {
            flags |= PageBucket::kMixedTick;
        }
        if (e.cmd.pass_id != first.cmd.pass_id) {
            flags |= PageBucket::kMixedPass;
        }
        if (e.group_id != kNoGroup) {
            const PartialGroup& g = m_partial_groups[e.group_id];
            if (g.compressed) {
                flags |= PageBucket::kHasCompressed;
            }
            if (g.any_host) {
                flags |= PageBucket::kHasHost;
            }
            if (g.mixed_tick || g.sample_tick != first.cmd.tick) {
                flags |= PageBucket::kMixedTick;
            }
            if (g.mixed_pass || g.sample_pass != first.cmd.pass_id) {
                flags |= PageBucket::kMixedPass;
            }
            if (g.first_unconsumed < g.members.size()) {
                flags |= PageBucket::kHasUnconsumed;
            }
            if (track_serials && (flags & PageBucket::kMultiResource) == 0) {
                AppendSerials(pb.serials, g.serials);
            }
        } else if (track_serials && (flags & PageBucket::kMultiResource) == 0) {
            PushCandidateSerial(pb.serials, e.cmd.serial);
        }
    }
    if (!track_serials || (flags & PageBucket::kMultiResource) != 0) {
        std::vector<std::uint64_t>{}.swap(pb.serials);
    } else if (pb.serials.size() > 1) {
        std::sort(pb.serials.begin(), pb.serials.end());
        pb.serials.erase(std::unique(pb.serials.begin(), pb.serials.end()), pb.serials.end());
        if (pb.serials.size() == 1 && (flags & PageBucket::kHasCompressed) == 0) {
            flags |= PageBucket::kSingleSerial;
            std::vector<std::uint64_t>{}.swap(pb.serials);
        }
    } else if (pb.serials.size() == 1 && (flags & PageBucket::kHasCompressed) == 0) {
        flags |= PageBucket::kSingleSerial;
        std::vector<std::uint64_t>{}.swap(pb.serials);
    }
    pb.latest_entry_id = latest_id;
    pb.flags = flags;
}

void PhysicalDependencyTracker::RefreshPageChunkSummary(PageChunk& chunk) {
    chunk.has_image_entry = false;
    chunk.has_unconsumed = false;
    chunk.has_multiple_resources = false;
    chunk.mixed_tick = false;
    chunk.mixed_pass = false;
    chunk.has_compressed = false;
    chunk.has_host = false;
    chunk.serials.clear();
    chunk.distinct_count = 0;
    chunk.distinct_hash = 0;
    chunk.queue_mask = 0;
    chunk.max_serial = 0;
    chunk.latest_cmd = {};
    chunk.latest_cmd_by_queue = {};
    chunk.sample_access = {};
    bool have_sample = false;
    for (const PageBucket& bucket : chunk.buckets) {
        for (const std::uint32_t id : bucket.entries) {
            const LiveEntry& e = m_entries[id];
            if (!e.active) {
                continue;
            }
            if (e.access.resource.domain == ResourceDomain::Image) {
                chunk.has_image_entry = true;
            }
            if (!chunk.has_unconsumed && e.unconsumed) {
                chunk.has_unconsumed = true;
            }
            if (IsHostCommand(e.cmd.kind)) {
                chunk.has_host = true;
            }
            if (have_sample) {
                chunk.mixed_tick |= e.cmd.tick != chunk.latest_cmd.tick;
                chunk.mixed_pass |= e.cmd.pass_id != chunk.latest_cmd.pass_id;
                chunk.has_multiple_resources |= e.cmd.queue != chunk.latest_cmd.queue ||
                                                !SameAliasMapping(chunk.sample_access, e.access);
            }
            if (e.group_id != kNoGroup) {
                const PartialGroup& g = m_partial_groups[e.group_id];
                if (g.compressed) {
                    chunk.has_compressed = true;
                }
                chunk.has_host |= g.any_host;
                const std::uint64_t ref_tick = have_sample ? chunk.latest_cmd.tick : e.cmd.tick;
                const std::uint32_t ref_pass =
                    have_sample ? chunk.latest_cmd.pass_id : e.cmd.pass_id;
                chunk.mixed_tick |= g.mixed_tick || g.sample_tick != ref_tick;
                chunk.mixed_pass |= g.mixed_pass || g.sample_pass != ref_pass;
                if (g.first_unconsumed < g.members.size()) {
                    chunk.has_unconsumed = true;
                }
                if (!chunk.has_multiple_resources && e.access.intent == AccessIntent::Write) {
                    AppendSerials(chunk.serials, g.serials);
                }
            } else if (!chunk.has_multiple_resources && e.access.intent == AccessIntent::Write) {
                PushCandidateSerial(chunk.serials, e.cmd.serial);
            }
            if (e.cmd.serial > chunk.max_serial) {
                chunk.max_serial = e.cmd.serial;
                chunk.latest_cmd = e.cmd;
            }
            const std::size_t q = std::min(static_cast<std::size_t>(e.cmd.queue),
                                           CommandHazardSummary::kTrackedQueues - 1);
            chunk.queue_mask =
                static_cast<std::uint8_t>(chunk.queue_mask | (std::uint8_t{1} << q));
            if (e.cmd.serial > chunk.latest_cmd_by_queue[q].serial) {
                chunk.latest_cmd_by_queue[q] = e.cmd;
            }
            if (!have_sample) {
                chunk.sample_access = e.access;
                have_sample = true;
            }
        }
    }
    if (chunk.has_multiple_resources || chunk.sample_access.intent != AccessIntent::Write) {
        std::vector<std::uint64_t>{}.swap(chunk.serials);
    } else if (!chunk.serials.empty()) {
        if (chunk.serials.size() > 1) {
            std::sort(chunk.serials.begin(), chunk.serials.end());
            chunk.serials.erase(std::unique(chunk.serials.begin(), chunk.serials.end()),
                                chunk.serials.end());
        }
        chunk.distinct_count = static_cast<std::uint32_t>(chunk.serials.size());
        std::uint64_t h = 0;
        for (const std::uint64_t s : chunk.serials) {
            h ^= MixSerial(s);
        }
        chunk.distinct_hash = h;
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
        const auto visit_chunk = [&](std::uint64_t chunk_key, const PageChunk& chunk) {
            if (first_page == last_page) {
                if (const PageBucket* pb = chunk.FindPage(first_page)) {
                    if ((range.begin & (kPageSize - 1)) < pb->end_offset) {
                        collect(pb->entries, false);
                    }
                }
            } else {
                std::uint64_t mask = chunk.RangeMask(chunk_key, first_page, last_page);
                while (mask != 0) {
                    const unsigned off = static_cast<unsigned>(std::countr_zero(mask));
                    mask &= (mask - 1);
                    const std::int8_t slot = chunk.slot_index[off];
                    collect(chunk.buckets[static_cast<std::size_t>(slot)].entries, false);
                }
            }
        };
        if (first_chunk == last_chunk) {
            const std::map<std::uint64_t, PageChunk>::const_iterator cit =
                index.page_chunks.find(first_chunk);
            if (cit != index.page_chunks.end()) {
                visit_chunk(cit->first, cit->second);
            }
        } else {
            for (std::map<std::uint64_t, PageChunk>::const_iterator cit =
                     index.page_chunks.lower_bound(first_chunk);
                 cit != index.page_chunks.end() && cit->first <= last_chunk; ++cit) {
                visit_chunk(cit->first, cit->second);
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
    if (writer.write_certainty != WriteCertainty::ProvenFull) {
        return false;
    }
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
    return SameResourceAndSubresourceCovers(newer, older);
}

bool PhysicalDependencyTracker::TryAppendPartialProducerLocked(const PhysicalAccess& access,
                                                               const CommandRecord& cmd) {
    // Interleaved or remapped commands lack proven FIFO order and must never merge or compress
    // with earlier producers. Host and GPU domains never merge.
    if (cmd.ordering_uncertain || m_partial_write_index.Empty()) {
        return false;
    }
    GatherOverlappingEntries(m_partial_write_index, access.range, m_trim_scratch);
    for (const std::uint32_t id : m_trim_scratch) {
        LiveEntry& e = m_entries[id];
        if (!e.active || e.cmd.ordering_uncertain || e.cmd.domain != cmd.domain ||
            e.cmd.queue != cmd.queue || e.access.range != access.range ||
            e.access.resource.domain != access.resource.domain ||
            e.access.resource.id != access.resource.id ||
            e.access.resource.address_space != access.resource.address_space ||
            e.access.resource.device_addr != access.resource.device_addr ||
            e.access.subresource != access.subresource ||
            e.access.stage != access.stage) {
            continue;
        }
        e.access.resource.version = std::max(e.access.resource.version, access.resource.version);
        e.access.resource.mapping_gen =
            std::max(e.access.resource.mapping_gen, access.resource.mapping_gen);
        if (e.group_id == kNoGroup) {
            const std::uint32_t gid = AllocPartialGroup();
            PartialGroup& g = m_partial_groups[gid];
            g.members.reserve(4);
            g.serials.reserve(4);
            g.members.push_back(PartialMember{
                .serial = e.cmd.serial,
                .tick = e.cmd.tick,
                .host_seq = e.cmd.host_seq,
                .retention_tick = e.cmd.retention_tick,
                .pass_id = e.cmd.pass_id,
                .kind = e.cmd.kind,
                .unconsumed = e.unconsumed,
            });
            g.serials.push_back(e.cmd.serial);
            g.distinct_count = 1;
            g.distinct_hash = MixSerial(e.cmd.serial);
            g.sample_tick = e.cmd.tick;
            g.sample_pass = e.cmd.pass_id;
            g.any_host = IsHostCommand(e.cmd.kind);
            g.first_unconsumed = e.unconsumed ? 0u : 1u;
            g.indexed_tick = RetentionTickForCommand(e.cmd);
            e.group_id = gid;
        }
        PartialGroup& g = m_partial_groups[e.group_id];
        const bool same_as_prev = !g.serials.empty() && g.serials.back() == cmd.serial;
        g.members.push_back(PartialMember{
            .serial = cmd.serial,
            .tick = cmd.tick,
            .host_seq = cmd.host_seq,
            .retention_tick = cmd.retention_tick,
            .pass_id = cmd.pass_id,
            .kind = cmd.kind,
            .unconsumed = true,
        });
        g.serials.push_back(cmd.serial);
        if (!same_as_prev) {
            ++g.distinct_count;
            g.distinct_hash ^= MixSerial(cmd.serial);
        }
        g.any_host |= IsHostCommand(cmd.kind);
        g.mixed_tick |= (cmd.tick != g.sample_tick);
        g.mixed_pass |= (cmd.pass_id != g.sample_pass);
        IncrementSerialRef(m_live_writer_serials, cmd, true);
        e.cmd = cmd;
        e.unconsumed = true;
        if (g.members.size() > kMaxExactPartialProducers) {
            const PartialMember front = g.members.front();
            DecrementSerialRef(m_live_writer_serials, front.serial, true);
            if (!m_live_writer_serials.contains(front.serial) &&
                !m_unknown_writer_serials.contains(front.serial)) {
                m_writers.erase(front.serial);
            }
            const std::uint64_t front_rt =
                cmd.domain == ExecutionDomain::Host ? front.retention_tick : front.tick;
            const bool front_host = IsHostCommand(front.kind);
            const bool front_indef_tick = (front_rt == 0);
            const bool front_indef_host =
                (cmd.domain == ExecutionDomain::Host && front.host_seq == 0);
            if (!g.compressed) {
                g.compressed = true;
                ++m_compressed_group_count;
                g.compressed_sample_tick = front.tick;
                g.compressed_sample_pass = front.pass_id;
                g.compressed_indefinite_tick = front_indef_tick;
                g.compressed_indefinite_host = front_indef_host;
                g.compressed_max_tick = front_indef_tick ? 0 : front_rt;
                g.compressed_max_host_seq = front_indef_host ? 0 : front.host_seq;
                if (front_host) {
                    g.compressed_has_host = true;
                    ++m_compressed_host_group_count;
                }
            } else {
                g.compressed_mixed_tick |= (front.tick != g.compressed_sample_tick);
                g.compressed_mixed_pass |= (front.pass_id != g.compressed_sample_pass);
                if (front_indef_tick) {
                    g.compressed_indefinite_tick = true;
                    g.compressed_max_tick = 0;
                } else if (!g.compressed_indefinite_tick) {
                    g.compressed_max_tick = std::max(g.compressed_max_tick, front_rt);
                }
                if (front_indef_host) {
                    g.compressed_indefinite_host = true;
                    g.compressed_max_host_seq = 0;
                } else if (!g.compressed_indefinite_host) {
                    g.compressed_max_host_seq = std::max(g.compressed_max_host_seq, front.host_seq);
                }
                if (front_host && !g.compressed_has_host) {
                    g.compressed_has_host = true;
                    ++m_compressed_host_group_count;
                }
            }
            g.members.erase(g.members.begin());
            g.serials.erase(g.serials.begin());
            if (g.first_unconsumed > 0) {
                --g.first_unconsumed;
            }
            if (g.serials.empty() || g.serials.front() != front.serial) {
                if (g.distinct_count > 0) {
                    --g.distinct_count;
                }
                g.distinct_hash ^= MixSerial(front.serial);
            }
        }
        const std::uint64_t new_rt = RetentionTickForCommand(cmd);
        if (new_rt != 0 && (g.indexed_tick == 0 || new_rt < g.indexed_tick)) {
            UnlinkTickLocked(id, RetentionQueueForCommand(e.cmd), g.indexed_tick);
            g.indexed_tick = new_rt;
            if (m_prune_on_complete.load(std::memory_order_relaxed)) {
                IndexTick(id, RetentionQueueForCommand(e.cmd), g.indexed_tick);
            }
        }
        MarkEntryDirty(id);
        return true;
    }
    return false;
}

bool PhysicalDependencyTracker::HasActiveRecording() const noexcept {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return false;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    return slot != nullptr && !slot->stack.empty();
}

std::uint64_t PhysicalDependencyTracker::ActiveMappingGen() const noexcept {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return 0;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    return (slot != nullptr && !slot->stack.empty()) ? slot->stack.back().command.mapping_gen : 0;
}

std::uint64_t PhysicalDependencyTracker::ActiveGpuMappingGen() const noexcept {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return 0;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    return (slot != nullptr && !slot->stack.empty()) ? slot->stack.back().command.gpu_mapping_gen
                                                     : 0;
}

void PhysicalDependencyTracker::UpdateActivePassId(std::uint32_t pass_id) noexcept {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    if (slot != nullptr && !slot->stack.empty()) {
        slot->stack.back().command.pass_id = pass_id;
    }
}

void PhysicalDependencyTracker::MarkCurrentOrderingUncertain(bool uncertain) noexcept {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    if (slot != nullptr && !slot->stack.empty()) {
        slot->stack.back().command.ordering_uncertain = uncertain;
    }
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

void PhysicalDependencyTracker::InsertUnknownWriterSentinelLocked(std::size_t lane_idx,
                                                                  const CommandRecord& cmd) {
    std::vector<CommandRecord>& lane = m_unknown_writers[lane_idx];
    std::erase_if(lane, [&](const CommandRecord& existing) {
        if (!UnknownDominates(cmd, existing)) {
            return false;
        }
        m_unknown_writer_serials.erase(existing.serial);
        if (!m_live_writer_serials.contains(existing.serial)) {
            m_writers.erase(existing.serial);
        }
        return true;
    });
    lane.push_back(cmd);
    m_unknown_writer_serials.insert(cmd.serial);
}

void PhysicalDependencyTracker::ConsumeUnknown(const CommandRecord& consumer, bool is_read) {
    // Strictly O(1) amortized per producer: checks known live serials first, then O(1) hash lookup
    // of live unknown-writer serials (no linear scan across unknown-writer sentinel vectors).
    while (!m_unconsumed_possible_writers.empty()) {
        const std::uint64_t serial = m_unconsumed_possible_writers.back();
        m_unconsumed_possible_writers.pop_back();
        const std::unordered_map<std::uint64_t, ProducerTrack>::iterator it =
            m_writers.find(serial);
        if (it == m_writers.end() || it->second.proven_consumed || it->second.possible_consumed) {
            continue;
        }
        if (m_live_writer_serials.contains(serial) ||
            (!m_unknown_writer_serials.empty() && m_unknown_writer_serials.contains(serial))) {
            RecordFirstConsumer(serial, consumer, is_read, false);
        } else {
            m_writers.erase(it);
        }
    }
    if (m_unconsumed_possible_writers.capacity() > 2048) {
        std::vector<std::uint64_t>{}.swap(m_unconsumed_possible_writers);
    }
}

void PhysicalDependencyTracker::RecordFirstConsumer(std::uint64_t producer_serial,
                                                    const CommandRecord& consumer, bool is_read,
                                                    bool confirmed) {
    const std::unordered_map<std::uint64_t, ProducerTrack>::iterator it =
        m_writers.find(producer_serial);
    if (it == m_writers.end() || it->second.proven_consumed) {
        return;
    }
    if (!confirmed) {
        if (it->second.possible_consumed) {
            return;
        }
        it->second.possible_consumed = true;
        it->second.affected_by_unknown_before_proven = true;
        ++m_stats.possible_first_consumers_recorded;
        if (IsComputeClass(it->second.kind)) {
            if (is_read) {
                ++m_stats.compute_possible_first_read_consumer;
            } else {
                ++m_stats.compute_possible_first_waw_consumer;
            }
        }
        return;
    }
    const ProducerTrack track = it->second;
    m_writers.erase(it);
    ++m_stats.first_consumers_recorded;
    if (IsComputeClass(track.kind)) {
        if (track.affected_by_unknown_before_proven) {
            ++m_stats.compute_confirmed_after_unknown;
        }
        if (is_read) {
            ++m_stats.compute_first_read_consumer;
        } else {
            ++m_stats.compute_first_waw_consumer;
        }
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
    const ResourceKey key{ref.domain, ref.id};
    ResourceLife& life = m_resource_life[key];
    if (!life.has_retired_version && !m_retired_versions.empty()) {
        const RetiredVersion& retired = m_retired_versions[ResourceKeyHash{}(key) % kRetiredSlots];
        if (retired.key == key) {
            life.has_retired_version = true;
            life.retired_version = retired.version;
        }
    }
    life.newest_version = std::max(life.newest_version, ref.version);
    if (life.has_retired_version && ref.version <= life.retired_version) {
        ++m_stats.stale_version_accesses;
        if (!life.queued) {
            life.queued = true;
            m_pending_retirements.push_back(key);
        }
    }
    const std::size_t q = static_cast<std::size_t>(cmd.queue);
    if (q >= kMaxLifetimeQueues || cmd.tick == 0) {
        life.untracked_queue = true;
    } else if (cmd.tick > life.last_use.ticks[q]) {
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
        const bool is_write = e.access.intent == AccessIntent::Write;
        const std::uint64_t solo_serial = e.cmd.serial;
        std::array<std::uint64_t, kMaxExactPartialProducers> group_serials{};
        std::size_t group_serial_count = 0;
        if (is_write && e.group_id != kNoGroup) {
            const std::vector<std::uint64_t>& src = m_partial_groups[e.group_id].serials;
            group_serial_count = std::min(src.size(), group_serials.size());
            std::copy_n(src.begin(), group_serial_count, group_serials.begin());
        }
        FreeEntry(entry_id);
        if (is_write) {
            if (group_serial_count != 0) {
                for (std::size_t i = 0; i < group_serial_count; ++i) {
                    const std::uint64_t s = group_serials[i];
                    if (!m_live_writer_serials.contains(s) &&
                        !m_unknown_writer_serials.contains(s)) {
                        m_writers.erase(s);
                    }
                }
            } else if (!m_live_writer_serials.contains(solo_serial) &&
                       !m_unknown_writer_serials.contains(solo_serial)) {
                m_writers.erase(solo_serial);
            }
        }
        return;
    }
    // Copy entry data before modifying/allocating since m_entries may reallocate on AllocEntry.
    const PhysicalAccess orig_access = e.access;
    const CommandRecord orig_cmd = e.cmd;
    const bool has_group = e.group_id != kNoGroup;
    PartialGroup orig_group;
    if (has_group) {
        orig_group = m_partial_groups[e.group_id];
    }
    FreeEntry(entry_id);
    if (cut.begin > orig_access.range.begin) {
        PhysicalAccess left = orig_access;
        left.range.end = cut.begin;
        if (has_group) {
            AllocEntryWithGroup(left, orig_cmd, orig_group);
        } else {
            AllocEntry(left, orig_cmd);
        }
    }
    if (cut.end < orig_access.range.end) {
        PhysicalAccess right = orig_access;
        const std::uint64_t delta = cut.end - orig_access.range.begin;
        right.range.begin = cut.end;
        if (right.resource.device_addr != 0) {
            right.resource.device_addr += delta;
        }
        if (has_group) {
            AllocEntryWithGroup(right, orig_cmd, orig_group);
        } else {
            AllocEntry(right, orig_cmd);
        }
    }
}

void PhysicalDependencyTracker::PublishQuery(std::uint64_t value_phys, std::uint64_t timestamp_phys,
                                             bool timestamped, std::uint64_t tick,
                                             std::uint16_t skip_mask) {
    ScopedDependencyCommand query(this, {.kind = CommandClass::Query, .tick = tick});
    const auto publish = [&](std::uint64_t phys, unsigned size, unsigned mask) {
        for (unsigned i = 0; i < size;) {
            if ((mask >> i) & 1u) {
                ++i;
                continue;
            }
            const unsigned start = i++;
            while (i < size && !((mask >> i) & 1u)) {
                ++i;
            }
            if (phys == 0 || phys > std::numeric_limits<std::uint64_t>::max() - i) {
                AddUnknownAccess(AccessIntent::Write, AccessStage::Query);
                return;
            }
            AddPhysicalAccess({.range = {phys + start, phys + i},
                               .intent = AccessIntent::Write, .stage = AccessStage::Query,
                               .resource = {.domain = ResourceDomain::Query}});
        }
    };
    publish(value_phys, timestamped ? 8u : 4u, skip_mask);
    if (timestamped) {
        publish(timestamp_phys, 8u, static_cast<unsigned>(skip_mask) >> 8);
    }
}

PhysicalDependencyTracker::Publication PhysicalDependencyTracker::BeginHostPublication() {
    std::scoped_lock lock{m_mutex};
    if (!m_publications) {
        m_publications = std::make_shared<const std::uint8_t>();
    }
    return m_publications;
}

void PhysicalDependencyTracker::AbortCommand() {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    if (slot == nullptr || slot->stack.empty() || !slot->stack.back().tentative) {
        return;
    }
    TlsRecorderState::Recycle(*slot, std::move(slot->stack.back()));
    slot->stack.pop_back();
    if (slot->stack.empty()) {
        m_recorder_state.fetch_sub(1, std::memory_order_acq_rel);
    }
}

bool PhysicalDependencyTracker::BeginCommand(const CommandDescriptor& desc, bool tentative) {
    if (!Enabled()) {
        return false;
    }
    const std::uint64_t reset_epoch = m_reset_epoch.load(std::memory_order_acquire);
    TlsRecorderState* tls = GetTlsRecorder(true);
    TlsRecorderState::TrackerSlot& slot = tls->GetOrCreateSlot(m_instance_id, reset_epoch);
    if (!slot.stack.empty() && (!slot.stack.back().tentative || tentative)) {
        return false;
    }

    bool interleaved = false;
    std::uint64_t start_epoch = 0;
    if (slot.stack.empty()) {
        std::uint64_t state = m_recorder_state.load(std::memory_order_relaxed);
        std::uint64_t next = 0;
        do {
            const std::uint64_t active = state & 0xFFFFu;
            const std::uint64_t epoch = state >> 16;
            interleaved = (active != 0);
            const std::uint64_t next_epoch = interleaved ? (epoch + 1) : epoch;
            next = (next_epoch << 16) | (active + 1);
        } while (!m_recorder_state.compare_exchange_weak(
            state, next, std::memory_order_acq_rel, std::memory_order_relaxed));
        start_epoch = next >> 16;
    } else {
        start_epoch = m_recorder_state.load(std::memory_order_acquire) >> 16;
    }

    TlsRecorderState::LocalRecording frame = TlsRecorderState::AcquireFrame(slot);
    frame.tentative = tentative;
    frame.interleaved = interleaved;
    frame.start_epoch = start_epoch;
    frame.command = CommandRecord{
        .kind = desc.kind,
        .tick = desc.tick,
        .queue = desc.queue,
        .pass_id = desc.pass_id != 0 ? desc.pass_id
                                     : m_pass_counter_atomic.load(std::memory_order_acquire),
        .mapping_gen = desc.mapping_gen,
        .gpu_mapping_gen = desc.gpu_mapping_gen,
        .address_space = desc.address_space,
    };
    if (desc.mapping_gen != 0) {
        std::uint64_t cur_gen = m_latest_mapping_gen_atomic.load(std::memory_order_acquire);
        if (desc.mapping_gen < cur_gen) {
            frame.stale_at_begin = true;
        } else {
            while (desc.mapping_gen > cur_gen &&
                   !m_latest_mapping_gen_atomic.compare_exchange_weak(
                       cur_gen, desc.mapping_gen, std::memory_order_acq_rel,
                       std::memory_order_acquire)) {
            }
            if (desc.mapping_gen < cur_gen) {
                frame.stale_at_begin = true;
            }
        }
    }
    slot.stack.push_back(std::move(frame));
    return true;
}

bool PhysicalDependencyTracker::HasActiveCommand() const noexcept {
    if (!Enabled()) {
        return false;
    }
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return false;
    }
    const std::uint64_t reset_epoch = m_reset_epoch.load(std::memory_order_acquire);
    const TlsRecorderState::TrackerSlot* slot = tls->FindSlot(m_instance_id, reset_epoch);
    return slot != nullptr && !slot->stack.empty();
}

void PhysicalDependencyTracker::AddUnknownAccessLocked(AccessIntent intent, AccessStage stage,
                                                       ResourceRef resource) {
    TlsRecorderState::AppendUnknownAccess(m_pending_reads, m_pending_writes, intent, stage,
                                          resource);
}

void PhysicalDependencyTracker::AddPhysicalAccess(const PhysicalAccess& access) {
    if (!Enabled()) {
        return;
    }
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    if (slot == nullptr || slot->stack.empty()) {
        return;
    }
    TlsRecorderState::AppendPhysicalAccess(
        slot->stack.back(), access, m_latest_mapping_gen_atomic.load(std::memory_order_acquire));
}

void PhysicalDependencyTracker::AddUnknownAccess(AccessIntent intent, AccessStage stage,
                                                 ResourceRef resource) {
    if (!Enabled()) {
        return;
    }
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return;
    }
    TlsRecorderState::TrackerSlot* slot =
        tls->FindSlot(m_instance_id, m_reset_epoch.load(std::memory_order_acquire));
    if (slot == nullptr || slot->stack.empty()) {
        return;
    }
    TlsRecorderState::LocalRecording& frame = slot->stack.back();
    TlsRecorderState::AppendUnknownAccess(frame.reads, frame.writes, intent, stage, resource);
}

bool PhysicalDependencyTracker::TryAddCachedDeviceAccess(const void* translator,
                                                         std::uint64_t device_addr,
                                                         std::uint64_t size, std::uint64_t map_gen,
                                                         AccessIntent intent, AccessStage stage,
                                                         const ResourceRef& resource,
                                                         const ImageSubresource& subresource,
                                                         WriteCertainty write_certainty) {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return true;
    }
    const std::uint64_t reset_epoch = m_reset_epoch.load(std::memory_order_acquire);
    TlsRecorderState::TrackerSlot* slot = tls->FindSlot(m_instance_id, reset_epoch);
    if (slot == nullptr || slot->stack.empty()) {
        return true;
    }
    if (!tls->span_cache) {
        return false;
    }
    const std::size_t idx = TlsRecorderState::SpanCacheIndex(device_addr, size);
    const TlsRecorderState::TlsCachedTranslation& entry = (*tls->span_cache)[idx];
    if (entry.tracker_id != m_instance_id || entry.reset_epoch != reset_epoch ||
        entry.translator != translator || entry.address_space != resource.address_space ||
        entry.mapping_gen != map_gen || entry.device_addr != device_addr || entry.size != size) {
        return false;
    }
    TlsRecorderState::LocalRecording& frame = slot->stack.back();
    const std::uint64_t latest_gen = m_latest_mapping_gen_atomic.load(std::memory_order_acquire);
    const std::uint32_t inline_count =
        std::min<std::uint32_t>(entry.span_count, TlsRecorderState::kInlineSpans);
    TlsRecorderState::EmitCachedSpans(frame, {entry.inline_spans.data(), inline_count}, intent,
                                      stage, resource, subresource, write_certainty, latest_gen);
    if (!entry.overflow_spans.empty()) {
        TlsRecorderState::EmitCachedSpans(frame, entry.overflow_spans, intent, stage, resource,
                                          subresource, write_certainty, latest_gen);
    }
    if (!entry.all_mapped || entry.span_count == 0) {
        TlsRecorderState::AppendUnknownAccess(frame.reads, frame.writes, intent, stage, resource);
    }
    return true;
}

void PhysicalDependencyTracker::StoreAndAddCachedDeviceAccess(
    const void* translator, std::uint64_t device_addr, std::uint64_t size, std::uint64_t map_gen,
    bool all_mapped, std::vector<CachedSpan> spans, AccessIntent intent, AccessStage stage,
    const ResourceRef& resource, const ImageSubresource& subresource,
    WriteCertainty write_certainty) {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return;
    }
    const std::uint64_t reset_epoch = m_reset_epoch.load(std::memory_order_acquire);
    TlsRecorderState::TrackerSlot* slot = tls->FindSlot(m_instance_id, reset_epoch);
    if (slot == nullptr || slot->stack.empty()) {
        return;
    }
    const std::size_t idx = TlsRecorderState::SpanCacheIndex(device_addr, size);
    TlsRecorderState::TlsCachedTranslation& entry = tls->SpanCache()[idx];
    entry.tracker_id = m_instance_id;
    entry.reset_epoch = reset_epoch;
    entry.translator = translator;
    entry.address_space = resource.address_space;
    entry.device_addr = device_addr;
    entry.size = size;
    entry.mapping_gen = map_gen;
    entry.all_mapped = all_mapped;
    entry.span_count = static_cast<std::uint32_t>(spans.size());
    entry.overflow_spans.clear();
    const std::uint32_t inline_count =
        std::min<std::uint32_t>(entry.span_count, TlsRecorderState::kInlineSpans);
    for (std::uint32_t i = 0; i < inline_count; ++i) {
        entry.inline_spans[i] = spans[i];
    }
    if (spans.size() > TlsRecorderState::kInlineSpans) {
        entry.overflow_spans.assign(spans.begin() + TlsRecorderState::kInlineSpans, spans.end());
    }
    TlsRecorderState::LocalRecording& frame = slot->stack.back();
    const std::uint64_t latest_gen = m_latest_mapping_gen_atomic.load(std::memory_order_acquire);
    TlsRecorderState::EmitCachedSpans(frame, spans, intent, stage, resource, subresource,
                                      write_certainty, latest_gen);
    if (!all_mapped || spans.empty()) {
        TlsRecorderState::AppendUnknownAccess(frame.reads, frame.writes, intent, stage, resource);
    }
}

CommandHazardSummary PhysicalDependencyTracker::CommitActiveCommandLocked() {
    const auto dedup_large = [](std::vector<PendingAccess>& list) {
        if (list.size() <= 16) {
            return;
        }
        const auto less_access = [](const PendingAccess& a, const PendingAccess& b) noexcept {
            if (a.unknown != b.unknown) {
                return a.unknown < b.unknown;
            }
            if (a.access.range.begin != b.access.range.begin) {
                return a.access.range.begin < b.access.range.begin;
            }
            if (a.access.range.end != b.access.range.end) {
                return a.access.range.end < b.access.range.end;
            }
            if (a.access.resource.id != b.access.resource.id) {
                return a.access.resource.id < b.access.resource.id;
            }
            if (a.access.resource.domain != b.access.resource.domain) {
                return a.access.resource.domain < b.access.resource.domain;
            }
            if (a.access.resource.device_addr != b.access.resource.device_addr) {
                return a.access.resource.device_addr < b.access.resource.device_addr;
            }
            if (a.access.resource.version != b.access.resource.version) {
                return a.access.resource.version < b.access.resource.version;
            }
            if (a.access.resource.mapping_gen != b.access.resource.mapping_gen) {
                return a.access.resource.mapping_gen < b.access.resource.mapping_gen;
            }
            if (a.access.resource.address_space != b.access.resource.address_space) {
                return a.access.resource.address_space < b.access.resource.address_space;
            }
            if (a.access.stage != b.access.stage) {
                return a.access.stage < b.access.stage;
            }
            if (a.access.subresource.base_level != b.access.subresource.base_level) {
                return a.access.subresource.base_level < b.access.subresource.base_level;
            }
            if (a.access.subresource.level_count != b.access.subresource.level_count) {
                return a.access.subresource.level_count < b.access.subresource.level_count;
            }
            if (a.access.subresource.base_layer != b.access.subresource.base_layer) {
                return a.access.subresource.base_layer < b.access.subresource.base_layer;
            }
            if (a.access.subresource.layer_count != b.access.subresource.layer_count) {
                return a.access.subresource.layer_count < b.access.subresource.layer_count;
            }
            if (a.access.subresource.aspect_mask != b.access.subresource.aspect_mask) {
                return a.access.subresource.aspect_mask < b.access.subresource.aspect_mask;
            }
            return a.access.subresource.is_3d < b.access.subresource.is_3d;
        };
        std::sort(list.begin(), list.end(), less_access);
        std::size_t out = 0;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (out != 0) {
                PendingAccess& prev = list[out - 1];
                const PendingAccess& cur = list[i];
                if (prev.unknown == cur.unknown && prev.access.stage == cur.access.stage &&
                    prev.access.resource == cur.access.resource &&
                    (prev.unknown || (prev.access.range == cur.access.range &&
                                      prev.access.subresource == cur.access.subresource))) {
                    if (cur.access.write_certainty == WriteCertainty::ProvenFull) {
                        prev.access.write_certainty = WriteCertainty::ProvenFull;
                    }
                    continue;
                }
            }
            if (out != i) {
                list[out] = list[i];
            }
            ++out;
        }
        list.resize(out);
    };
    dedup_large(m_pending_reads);
    dedup_large(m_pending_writes);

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
    summary.has_host_dependency = IsHostCommand(cmd.kind);
    summary.has_unknown = cmd_has_unknown;
    if (cmd_has_unknown) {
        ++m_stats.unknown_commands_by_class[class_idx];
    } else if (!m_pending_reads.empty() || !m_pending_writes.empty()) {
        ++m_stats.exact_commands_by_class[class_idx];
    }

    // Helper: checks if a query range is completely covered by live Writers with serial >=
    // `min_serial` that subsume `query`. Used only when m_unknown_writer or m_unknown_reader is
    // active (`min_serial = writer.serial + 1` for unknown_writer, `reader.serial` for
    // unknown_reader because same-command writes follow same-command reads).
    std::vector<PhysicalInterval> pending;
    const auto covered_by_writers_from = [&](const PhysicalAccess& query,
                                             std::uint64_t min_serial, bool summarized,
                                             std::uint64_t min_summary_max_serial) -> bool {
        if (m_latest_full_write_serial < min_serial) {
            return false;
        }
        // Summaries only bound small writes. Wider overlapping writers are collected
        // separately and may cover a page even when every small write there is old.
        if (summarized && min_summary_max_serial < min_serial &&
            std::none_of(m_query_scratch.begin(), m_query_scratch.end(), [&](std::uint32_t id) {
                return m_entries[id].cmd.serial >= min_serial;
            })) {
            return false;
        }
        // Walk only the covered prefix. For large summarized ranges expand one page
        // at a time without touching m_query_scratch or m_query_epoch.
        std::uint64_t cursor = query.range.begin;
        const auto scan_bucket = [&](const std::vector<std::uint32_t>& bucket) -> bool {
            for (const std::uint32_t id : bucket) {
                const LiveEntry& e = m_entries[id];
                if (!e.active || e.cmd.serial < min_serial || e.access.range.end <= cursor ||
                    e.access.range.begin >= query.range.end || !WriteSubsumes(e.access, query)) {
                    continue;
                }
                if (e.access.range.begin <= cursor) {
                    cursor = e.access.range.end;
                    if (cursor >= query.range.end) {
                        return true;
                    }
                } else {
                    pending.push_back(e.access.range);
                }
            }
            return false;
        };
        do {
            const std::uint64_t start = cursor;
            pending.clear();
            if (summarized) {
                const std::uint64_t chunk_key = start >> kSuperBits;
                if (!m_write_index.page_chunks.empty()) {
                    const std::map<std::uint64_t, PageChunk>::const_iterator cit =
                        m_write_index.page_chunks.find(chunk_key);
                    if (cit != m_write_index.page_chunks.end()) {
                        const PageBucket* pb = cit->second.FindPage(start >> kPageBits);
                        if (pb != nullptr && scan_bucket(pb->entries)) {
                            return true;
                        }
                    }
                }
                if (!m_write_index.super_buckets.empty()) {
                    const std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator sit =
                        m_write_index.super_buckets.find(chunk_key);
                    if (sit != m_write_index.super_buckets.end() && scan_bucket(sit->second)) {
                        return true;
                    }
                }
                if (!m_write_index.mega_buckets.empty()) {
                    const std::map<std::uint64_t, std::vector<std::uint32_t>>::const_iterator mit =
                        m_write_index.mega_buckets.find(start >> kMegaBits);
                    if (mit != m_write_index.mega_buckets.end() && scan_bucket(mit->second)) {
                        return true;
                    }
                }
                if (!m_write_index.huge_entries.empty() && scan_bucket(m_write_index.huge_entries)) {
                    return true;
                }
            } else if (scan_bucket(m_query_scratch)) {
                return true;
            }
            if (cursor == start) {
                return false;
            }
            // Out-of-order spans may still bridge the gap. Repeated subtraction
            // from a growing list of holes would be quadratic on sparse ranges.
            if (!pending.empty()) {
                std::sort(pending.begin(), pending.end(),
                          [](PhysicalInterval a, PhysicalInterval b) { return a.begin < b.begin; });
                for (const PhysicalInterval span : pending) {
                    if (span.begin > cursor) {
                        break;
                    }
                    cursor = std::max(cursor, span.end);
                }
            }
            if (!summarized || (cursor >> kPageBits) == (start >> kPageBits)) {
                break;
            }
        } while (cursor < query.range.end);
        return cursor >= query.range.end;
    };

    const auto record_hazard_meta = [&](const CommandRecord& producer,
                                        const PhysicalAccess* prod_access,
                                        const PhysicalAccess* cons_access) {
        summary.has_host_dependency |= IsHostCommand(producer.kind);
        summary.has_unknown |= prod_access == nullptr || cons_access == nullptr;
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

    m_seen_raw_scratch.clear();
    m_seen_waw_scratch.clear();
    // A windowed oracle needs identities only within its window. Avoid walking
    // potentially millions of historical writers for unknown extents.
    const auto collect_window = [&](std::vector<std::uint64_t>& out) {
        if (!m_shadow_tracker) {
            return;
        }
        for (std::map<std::uint64_t, LiveSerialRef>::const_iterator it =
                 m_live_writer_serials.lower_bound(m_oracle_window_start_serial);
             it != m_live_writer_serials.end(); ++it) {
            PushCandidateSerial(out, it->first);
        }
        for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
            for (const CommandRecord& uw : lane) {
                if (uw.serial >= m_oracle_window_start_serial) {
                    PushCandidateSerial(out, uw.serial);
                }
            }
        }
    };
    const bool exact_oracle_mode = m_exact_unknown_sets || (m_oracle_enabled && !m_shadow_tracker);
    bool has_any_unknown_writer = false;
    for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
        if (!lane.empty()) {
            has_any_unknown_writer = true;
            break;
        }
    }
    // A summary may stand in for multiple spans only if one queue and mapping
    // account for every entry. Both oracle modes run the same page path.
    // Resolve homogeneous pages directly. Expand ambiguous pages for exact metadata.
    const auto gather_with_chunk_summary = [&](SpatialIndex& idx, const PhysicalAccess& query,
                                               bool for_reads_war, auto&& on_full_chunk,
                                               auto&& on_full_page,
                                               std::uint64_t& min_summary_max_serial) -> bool {
        bool skipped_any = false;
        min_summary_max_serial = std::numeric_limits<std::uint64_t>::max();
        m_query_scratch.clear();
        if (idx.Empty()) {
            return false;
        }
        const std::uint64_t epoch = ++m_query_epoch;
        const auto collect = [&](const std::vector<std::uint32_t>& bucket, bool filter_4k_page) {
            for (const std::uint32_t id : bucket) {
                LiveEntry& e = m_entries[id];
                if (!e.active || e.last_seen_query == epoch) {
                    continue;
                }
                if (!e.access.range.Overlaps(query.range)) {
                    if (!filter_4k_page || e.access.range.Shares4KiBPage(query.range)) {
                        e.last_seen_query = epoch;
                        ++m_stats.page_only_false_deps;
                    }
                    continue;
                }
                e.last_seen_query = epoch;
                m_query_scratch.push_back(id);
            }
        };
        collect(idx.huge_entries, true);
        const auto gather_map =
            [&](const std::map<std::uint64_t, std::vector<std::uint32_t>>& map,
                std::uint64_t shift) {
                if (map.empty()) {
                    return;
                }
                const std::uint64_t first = query.range.begin >> shift;
                const std::uint64_t last = (query.range.end - 1) >> shift;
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
        gather_map(idx.super_buckets, kSuperBits);
        gather_map(idx.mega_buckets, kMegaBits);

        const auto account_mixed = [&](bool ticks, bool passes, const CommandRecord& latest) {
            if (ticks && latest.tick == cmd.tick) {
                summary.has_cross_tick = true;
                ++m_stats.cross_tick_hazards;
            }
            if (passes && latest.pass_id == cmd.pass_id) {
                ++m_stats.cross_pass_hazards;
            }
        };
        const auto visit_page = [&](std::uint64_t page_key, PageBucket& pb) {
            const std::uint64_t page_begin = page_key << kPageBits;
            const std::uint64_t page_end = (page_key + 1) << kPageBits;
            if (page_end > page_begin && pb.entries.size() > 1 && query.range.begin <= page_begin &&
                query.range.end >= page_end) {
                if ((pb.flags & PageBucket::kDirty) != 0) {
                    RefreshPageBucketSummary(pb);
                }
                const bool image_safe = (pb.flags & PageBucket::kHasImage) == 0 ||
                                        query.resource.domain != ResourceDomain::Image;
                if (image_safe && (pb.flags & PageBucket::kMultiResource) == 0) {
                    if (for_reads_war) {
                        if (!pb.entries.empty()) {
                            account_mixed(pb.flags & PageBucket::kMixedTick, pb.flags & PageBucket::kMixedPass,
                                          m_entries[pb.latest_entry_id].cmd);
                            on_full_page(pb);
                            return;
                        }
                    } else if ((pb.flags & PageBucket::kHasUnconsumed) == 0 &&
                               !pb.entries.empty()) {
                        skipped_any = true;
                        const std::uint64_t pmax = m_entries[pb.latest_entry_id].cmd.serial;
                        if (pmax < min_summary_max_serial) {
                            min_summary_max_serial = pmax;
                        }
                        account_mixed(pb.flags & PageBucket::kMixedTick, pb.flags & PageBucket::kMixedPass,
                                      m_entries[pb.latest_entry_id].cmd);
                        on_full_page(pb);
                        return;
                    } else if ((pb.flags & PageBucket::kHasUnconsumed) != 0) {
                        pb.flags = static_cast<std::uint16_t>(pb.flags & ~PageBucket::kHasUnconsumed);
                    }
                }
            }
            collect(pb.entries, false);
        };

        if (!idx.page_chunks.empty()) {
            const std::uint64_t first_chunk = query.range.begin >> kSuperBits;
            const std::uint64_t last_chunk = (query.range.end - 1) >> kSuperBits;
            const std::uint64_t first_page = query.range.begin >> kPageBits;
            const std::uint64_t last_page = (query.range.end - 1) >> kPageBits;
            const auto visit_chunk = [&](std::uint64_t chunk_key, PageChunk& chunk) {
                const std::uint64_t chunk_begin = chunk_key << kSuperBits;
                const std::uint64_t chunk_end = (chunk_key + 1) << kSuperBits;
                const bool full_chunk =
                    chunk_end > chunk_begin && query.range.begin <= chunk_begin &&
                    query.range.end >= chunk_end;
                if (full_chunk) {
                    if (chunk.summary_dirty) {
                        RefreshPageChunkSummary(chunk);
                    }
                    const bool image_safe =
                        !chunk.has_image_entry || query.resource.domain != ResourceDomain::Image;
                    if (image_safe && !chunk.has_multiple_resources &&
                        (for_reads_war || !chunk.has_unconsumed) &&
                        chunk.max_serial != 0) {
                        skipped_any = true;
                        if (chunk.max_serial < min_summary_max_serial) {
                            min_summary_max_serial = chunk.max_serial;
                        }
                        account_mixed(chunk.mixed_tick, chunk.mixed_pass, chunk.latest_cmd);
                        on_full_chunk(chunk);
                        return;
                    }
                    if (!for_reads_war && image_safe && chunk.has_unconsumed) {
                        chunk.has_unconsumed = false;
                    }
                }
                if (first_page == last_page) {
                    if (PageBucket* pb = chunk.FindPage(first_page)) {
                        // Sparse ascending stores often touch hundreds of disjoint
                        // spans per page. Wider tiers have already been collected.
                        if ((query.range.begin & (kPageSize - 1)) >= pb->end_offset) {
                            m_stats.page_only_false_deps += pb->entries.size();
                        } else {
                            visit_page(first_page, *pb);
                        }
                    }
                } else {
                    const std::uint64_t chunk_base_page =
                        chunk_key << PageChunk::kPagesPerChunkShift;
                    std::uint64_t mask = chunk.RangeMask(chunk_key, first_page, last_page);
                    while (mask != 0) {
                        const unsigned off = static_cast<unsigned>(std::countr_zero(mask));
                        mask &= (mask - 1);
                        const std::int8_t slot = chunk.slot_index[off];
                        visit_page(chunk_base_page | off,
                                   chunk.buckets[static_cast<std::size_t>(slot)]);
                    }
                }
            };
            if (first_chunk == last_chunk) {
                const std::map<std::uint64_t, PageChunk>::iterator cit =
                    idx.page_chunks.find(first_chunk);
                if (cit != idx.page_chunks.end()) {
                    visit_chunk(cit->first, cit->second);
                }
            } else {
                for (std::map<std::uint64_t, PageChunk>::iterator cit =
                         idx.page_chunks.lower_bound(first_chunk);
                     cit != idx.page_chunks.end() && cit->first <= last_chunk; ++cit) {
                    visit_chunk(cit->first, cit->second);
                }
            }
        }
        return skipped_any;
    };

    const auto record_partial_group_meta = [&](LiveEntry& e, PartialGroup& g,
                                             const PhysicalAccess& consumer_access, bool is_read) {
        if (e.unconsumed) [[unlikely]] {
            for (std::size_t i = g.first_unconsumed; i < g.members.size(); ++i) {
                if (g.members[i].unconsumed) {
                    g.members[i].unconsumed = false;
                    RecordFirstConsumer(g.members[i].serial, cmd, is_read, true);
                }
            }
            g.first_unconsumed = static_cast<std::uint32_t>(g.members.size());
            e.unconsumed = false;
        }
        if (g.compressed) {
            summary.producer_sets_complete = false;
            summary.has_transitive_frontier = true;
        }
        summary.has_host_dependency |= g.any_host;
        if (g.mixed_tick || g.sample_tick != cmd.tick) {
            summary.has_cross_tick = true;
            ++m_stats.cross_tick_hazards;
        }
        if (e.cmd.queue != cmd.queue) {
            summary.has_cross_queue = true;
            ++m_stats.cross_queue_hazards;
        }
        if (g.mixed_pass || g.sample_pass != cmd.pass_id) {
            ++m_stats.cross_pass_hazards;
        }
        if (IsAliasConflict(e.access, consumer_access)) {
            summary.has_alias = true;
            ++m_stats.alias_hazards;
        }
    };

    // 1. Evaluate Reads against existing live Writers (RAW).
    const PageChunk* fast_raw_chunk = nullptr;
    const PartialGroup* fast_raw_group = nullptr;
    const auto flush_fast_raw_chunk = [&]() {
        if (fast_raw_chunk != nullptr) {
            AppendSerials(m_seen_raw_scratch, fast_raw_chunk->serials);
            fast_raw_chunk = nullptr;
        }
        if (fast_raw_group != nullptr) {
            AppendSerials(m_seen_raw_scratch, fast_raw_group->serials);
            fast_raw_group = nullptr;
        }
    };
    const auto push_raw_serial = [&](std::uint64_t s) {
        if (fast_raw_chunk != nullptr || fast_raw_group != nullptr) [[unlikely]] {
            flush_fast_raw_chunk();
        }
        PushCandidateSerial(m_seen_raw_scratch, s);
    };
    for (const PendingAccess& r : m_pending_reads) {
        ++m_stats.total_accesses;
        ++m_stats.read_accesses;
        TouchResourceUse(r.access.resource, cmd);
        if (r.unknown) {
            ++m_stats.unknown_reads;
            const bool has_compressed = m_compressed_group_count != 0;
            if (has_compressed) {
                summary.producer_sets_complete = false;
                summary.has_transitive_frontier = true;
            }
            std::uint64_t latest = 0;
            CommandRecord latest_cmd{};
            if (exact_oracle_mode) {
                for (const auto& [serial, entry] : m_live_writer_serials) {
                    push_raw_serial(serial);
                    if (serial > latest) {
                        latest = serial;
                        latest_cmd = entry.ToRecord(serial);
                    }
                }
                for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
                    for (const CommandRecord& uw : lane) {
                        push_raw_serial(uw.serial);
                        if (uw.serial > latest) {
                            latest = uw.serial;
                            latest_cmd = uw;
                        }
                    }
                }
            } else {
                summary.producer_sets_complete = false;
                if (m_shadow_tracker) {
                    flush_fast_raw_chunk();
                    collect_window(m_seen_raw_scratch);
                }
                if (!m_live_writer_serials.empty()) {
                    const std::map<std::uint64_t, LiveSerialRef>::const_reverse_iterator it =
                        m_live_writer_serials.rbegin();
                    latest = it->first;
                    latest_cmd = it->second.ToRecord(it->first);
                }
                for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
                    for (const CommandRecord& uw : lane) {
                        if (uw.serial > latest) {
                            latest = uw.serial;
                            latest_cmd = uw;
                        }
                    }
                }
            }
            ConsumeUnknown(cmd, true);
            if (latest != 0 || has_compressed) {
                summary.has_raw = true;
                summary.latest_raw_producer = std::max(summary.latest_raw_producer, latest);
                summary.has_host_dependency |= HasAnyLiveHostWriterLocked();
                ++m_stats.raw_hazards;
                if (latest != 0) {
                    record_hazard_meta(latest_cmd, nullptr, nullptr);
                }
            }
            continue;
        }
        const auto eval_raw_entries = [&]() {
            for (const std::uint32_t id : m_query_scratch) {
                LiveEntry& e = m_entries[id];
                if (!e.active || e.access.intent != AccessIntent::Write) {
                    continue;
                }
                if (!AccessesOverlap(e.access, r.access)) {
                    ++m_stats.subresource_disjoint_avoided;
                    continue;
                }
                summary.has_raw = true;
                summary.latest_raw_producer = std::max(summary.latest_raw_producer, e.cmd.serial);
                if (e.group_id != kNoGroup) {
                    PartialGroup& g = m_partial_groups[e.group_id];
                    record_partial_group_meta(e, g, r.access, true);
                    ++m_stats.raw_hazards;
                    if (fast_raw_chunk == nullptr && fast_raw_group == nullptr &&
                        m_seen_raw_scratch.empty()) {
                        fast_raw_group = &g;
                    } else if (fast_raw_group != &g) {
                        flush_fast_raw_chunk();
                        AppendSerials(m_seen_raw_scratch, g.serials);
                    }
                } else {
                    push_raw_serial(e.cmd.serial);
                    ++m_stats.raw_hazards;
                    if (e.unconsumed) [[unlikely]] {
                        e.unconsumed = false;
                        RecordFirstConsumer(e.cmd.serial, cmd, true, true);
                    }
                    record_hazard_meta(e.cmd, &e.access, &r.access);
                }
            }
        };
        const auto on_raw_chunk = [&](const PageChunk& chunk) {
            summary.has_raw = true;
            summary.used_chunk_summary = true;
            summary.has_host_dependency |= chunk.has_host;
            if (chunk.has_compressed) {
                summary.producer_sets_complete = false;
                summary.has_transitive_frontier = true;
            }
            if (fast_raw_chunk == nullptr && fast_raw_group == nullptr &&
                m_seen_raw_scratch.empty()) {
                fast_raw_chunk = &chunk;
            } else if (fast_raw_chunk != &chunk) {
                flush_fast_raw_chunk();
                AppendSerials(m_seen_raw_scratch, chunk.serials);
            }
            summary.latest_raw_producer = std::max(summary.latest_raw_producer, chunk.max_serial);
            ++m_stats.raw_hazards;
            record_hazard_meta(chunk.latest_cmd,
                               chunk.has_multiple_resources ? nullptr : &chunk.sample_access,
                               &r.access);
        };
        const auto on_raw_page = [&](const PageBucket& pb) {
            const LiveEntry& latest = m_entries[pb.latest_entry_id];
            summary.has_raw = true;
            summary.used_chunk_summary = true;
            summary.has_host_dependency |= (pb.flags & PageBucket::kHasHost) != 0;
            if ((pb.flags & PageBucket::kHasCompressed) != 0) {
                summary.producer_sets_complete = false;
                summary.has_transitive_frontier = true;
            }
            if ((pb.flags & PageBucket::kSingleSerial) != 0) {
                push_raw_serial(latest.cmd.serial);
            } else {
                flush_fast_raw_chunk();
                AppendSerials(m_seen_raw_scratch, pb.serials);
            }
            summary.latest_raw_producer = std::max(summary.latest_raw_producer, latest.cmd.serial);
            ++m_stats.raw_hazards;
            record_hazard_meta(latest.cmd,
                               (pb.flags & PageBucket::kMultiResource) != 0 ? nullptr
                                                                            : &latest.access,
                               &r.access);
        };
        std::uint64_t raw_min_summary_max = std::numeric_limits<std::uint64_t>::max();
        const bool summarized = gather_with_chunk_summary(
            m_write_index, r.access, false, on_raw_chunk, on_raw_page, raw_min_summary_max);
        eval_raw_entries();
        if (has_any_unknown_writer) {
            for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
                for (const CommandRecord& uw : lane) {
                    if (!covered_by_writers_from(r.access, uw.serial + 1, summarized,
                                                 raw_min_summary_max)) {
                        summary.has_raw = true;
                        summary.latest_raw_producer =
                            std::max(summary.latest_raw_producer, uw.serial);
                        push_raw_serial(uw.serial);
                        ++m_stats.raw_hazards;
                        RecordFirstConsumer(uw.serial, cmd, true, false);
                        record_hazard_meta(uw, nullptr, nullptr);
                    }
                }
            }
        }
        if (!m_partial_write_index.Empty()) {
            std::uint64_t dummy_min = 0;
            (void)gather_with_chunk_summary(m_partial_write_index, r.access, false, on_raw_chunk,
                                            on_raw_page, dummy_min);
            eval_raw_entries();
        }
    }
    if (m_shadow_tracker ||
        (m_oracle_enabled && ((fast_raw_chunk != nullptr && fast_raw_chunk->has_compressed) ||
                              (fast_raw_group != nullptr && fast_raw_group->compressed)))) {
        flush_fast_raw_chunk();
    }
    if (fast_raw_chunk != nullptr) {
        summary.raw_producer_count = fast_raw_chunk->distinct_count;
        summary.raw_producer_hash = fast_raw_chunk->distinct_hash;
    } else if (fast_raw_group != nullptr) {
        summary.raw_producer_count = fast_raw_group->distinct_count;
        summary.raw_producer_hash = fast_raw_group->distinct_hash;
    } else {
        FinalizeDistinctSerials(m_seen_raw_scratch, summary.raw_producer_count,
                                summary.raw_producer_hash);
    }

    // 2. Evaluate Writes against existing live Readers (WAR) and Writers (WAW).
    const PartialGroup* fast_waw_group = nullptr;
    const auto flush_fast_waw = [&]() {
        if (fast_waw_group != nullptr) {
            AppendSerials(m_seen_waw_scratch, fast_waw_group->serials);
            fast_waw_group = nullptr;
        }
    };
    const auto push_waw_serial = [&](std::uint64_t s) {
        if (fast_waw_group != nullptr) [[unlikely]] {
            flush_fast_waw();
        }
        PushCandidateSerial(m_seen_waw_scratch, s);
    };
    bool had_unknown_write = false;
    for (const PendingAccess& w : m_pending_writes) {
        ++m_stats.total_accesses;
        ++m_stats.write_accesses;
        TouchResourceUse(w.access.resource, cmd);
        if (w.unknown) {
            ++m_stats.unknown_writes;
            had_unknown_write = true;
            const bool has_compressed = m_compressed_group_count != 0;
            if (has_compressed) {
                summary.producer_sets_complete = false;
                summary.has_transitive_frontier = true;
            }
            std::uint64_t latest_w = 0;
            std::uint64_t latest_r = 0;
            CommandRecord latest_w_cmd{};
            CommandRecord latest_r_cmd{};
            if (exact_oracle_mode) {
                for (const auto& [serial, entry] : m_live_writer_serials) {
                    push_waw_serial(serial);
                    if (serial > latest_w) {
                        latest_w = serial;
                        latest_w_cmd = entry.ToRecord(serial);
                    }
                }
                for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
                    for (const CommandRecord& uw : lane) {
                        push_waw_serial(uw.serial);
                        if (uw.serial > latest_w) {
                            latest_w = uw.serial;
                            latest_w_cmd = uw;
                        }
                    }
                }
            } else {
                summary.producer_sets_complete = false;
                if (m_shadow_tracker) {
                    flush_fast_waw();
                    collect_window(m_seen_waw_scratch);
                }
                if (!m_live_writer_serials.empty()) {
                    const std::map<std::uint64_t, LiveSerialRef>::const_reverse_iterator it =
                        m_live_writer_serials.rbegin();
                    latest_w = it->first;
                    latest_w_cmd = it->second.ToRecord(it->first);
                }
                for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
                    for (const CommandRecord& uw : lane) {
                        if (uw.serial > latest_w) {
                            latest_w = uw.serial;
                            latest_w_cmd = uw;
                        }
                    }
                }
            }
            for (std::size_t lane = 0; lane < kTotalLanes; ++lane) {
                if (!m_live_reader_serials_by_lane[lane].empty()) {
                    const std::map<std::uint64_t, LiveSerialRef>::const_reverse_iterator it =
                        m_live_reader_serials_by_lane[lane].rbegin();
                    const CommandRecord rrec = it->second.ToRecord(it->first);
                    RecordWarByQueue(summary, rrec);
                    if (rrec.serial > latest_r) {
                        latest_r = rrec.serial;
                        latest_r_cmd = rrec;
                    }
                }
                for (const CommandRecord& urec : m_unknown_readers[lane]) {
                    RecordWarByQueue(summary, urec);
                    if (urec.serial > latest_r) {
                        latest_r = urec.serial;
                        latest_r_cmd = urec;
                    }
                }
            }
            ConsumeUnknown(cmd, false);
            if (latest_w != 0 || has_compressed) {
                summary.has_waw = true;
                summary.latest_waw_producer = std::max(summary.latest_waw_producer, latest_w);
                summary.has_host_dependency |= HasAnyLiveHostWriterLocked();
                ++m_stats.waw_hazards;
                if (latest_w != 0) {
                    record_hazard_meta(latest_w_cmd, nullptr, nullptr);
                }
            }
            if (latest_r != 0) {
                summary.has_war = true;
                summary.latest_war_producer = std::max(summary.latest_war_producer, latest_r);
                summary.has_host_dependency |= HasAnyLiveHostReaderLocked();
                ++m_stats.war_hazards;
                record_hazard_meta(latest_r_cmd, nullptr, nullptr);
            }
            continue;
        }
        std::uint64_t war_dummy_min = 0;
        (void)gather_with_chunk_summary(
            m_read_index, w.access, true,
            [&](const PageChunk& chunk) {
                summary.has_war = true;
                summary.used_chunk_summary = true;
                summary.has_host_dependency |= chunk.has_host;
                for (std::size_t q = 0; q < CommandHazardSummary::kTrackedQueues; ++q) {
                    if ((chunk.queue_mask & (std::uint8_t{1} << q)) != 0) {
                        const CommandRecord& qrec = chunk.latest_cmd_by_queue[q];
                        RecordWarByQueue(summary, qrec);
                        summary.latest_war_producer =
                            std::max(summary.latest_war_producer, qrec.serial);
                    }
                }
                ++m_stats.war_hazards;
                record_hazard_meta(chunk.latest_cmd,
                                   chunk.has_multiple_resources ? nullptr
                                                                : &chunk.sample_access,
                                   &w.access);
            },
            [&](const PageBucket& pb) {
                const LiveEntry& latest = m_entries[pb.latest_entry_id];
                summary.has_war = true;
                summary.used_chunk_summary = true;
                summary.has_host_dependency |= (pb.flags & PageBucket::kHasHost) != 0;
                RecordWarByQueue(summary, latest.cmd);
                summary.latest_war_producer =
                    std::max(summary.latest_war_producer, latest.cmd.serial);
                ++m_stats.war_hazards;
                record_hazard_meta(latest.cmd,
                                   (pb.flags & PageBucket::kMultiResource) != 0
                                       ? nullptr
                                       : &latest.access,
                                   &w.access);
            },
            war_dummy_min);
        for (const std::uint32_t id : m_query_scratch) {
            const LiveEntry& e = m_entries[id];
            if (!e.active) {
                continue;
            }
            if (!AccessesOverlap(e.access, w.access)) {
                ++m_stats.subresource_disjoint_avoided;
                continue;
            }
            summary.has_war = true;
            summary.latest_war_producer = std::max(summary.latest_war_producer, e.cmd.serial);
            RecordWarByQueue(summary, e.cmd);
            ++m_stats.war_hazards;
            record_hazard_meta(e.cmd, &e.access, &w.access);
        }
        const auto eval_waw_entries = [&]() {
            for (const std::uint32_t id : m_query_scratch) {
                LiveEntry& e = m_entries[id];
                if (!e.active) {
                    continue;
                }
                if (!AccessesOverlap(e.access, w.access)) {
                    ++m_stats.subresource_disjoint_avoided;
                    continue;
                }
                summary.has_waw = true;
                summary.latest_waw_producer = std::max(summary.latest_waw_producer, e.cmd.serial);
                if (e.group_id != kNoGroup) {
                    PartialGroup& g = m_partial_groups[e.group_id];
                    record_partial_group_meta(e, g, w.access, false);
                    ++m_stats.waw_hazards;
                    if (fast_waw_group == nullptr && m_seen_waw_scratch.empty()) {
                        fast_waw_group = &g;
                    } else if (fast_waw_group != &g) {
                        flush_fast_waw();
                        AppendSerials(m_seen_waw_scratch, g.serials);
                    }
                } else {
                    push_waw_serial(e.cmd.serial);
                    ++m_stats.waw_hazards;
                    if (e.unconsumed) [[unlikely]] {
                        e.unconsumed = false;
                        RecordFirstConsumer(e.cmd.serial, cmd, false, true);
                    }
                    record_hazard_meta(e.cmd, &e.access, &w.access);
                }
            }
        };
        const auto on_waw_chunk = [&](const PageChunk& chunk) {
            summary.has_waw = true;
            summary.used_chunk_summary = true;
            summary.has_host_dependency |= chunk.has_host;
            if (chunk.has_compressed) {
                summary.producer_sets_complete = false;
                summary.has_transitive_frontier = true;
            }
            flush_fast_waw();
            AppendSerials(m_seen_waw_scratch, chunk.serials);
            summary.latest_waw_producer = std::max(summary.latest_waw_producer, chunk.max_serial);
            ++m_stats.waw_hazards;
            record_hazard_meta(chunk.latest_cmd,
                               chunk.has_multiple_resources ? nullptr : &chunk.sample_access,
                               &w.access);
        };
        const auto on_waw_page = [&](const PageBucket& pb) {
            const LiveEntry& latest = m_entries[pb.latest_entry_id];
            summary.has_waw = true;
            summary.used_chunk_summary = true;
            summary.has_host_dependency |= (pb.flags & PageBucket::kHasHost) != 0;
            if ((pb.flags & PageBucket::kHasCompressed) != 0) {
                summary.producer_sets_complete = false;
                summary.has_transitive_frontier = true;
            }
            if ((pb.flags & PageBucket::kSingleSerial) != 0) {
                push_waw_serial(latest.cmd.serial);
            } else {
                flush_fast_waw();
                AppendSerials(m_seen_waw_scratch, pb.serials);
            }
            summary.latest_waw_producer = std::max(summary.latest_waw_producer, latest.cmd.serial);
            ++m_stats.waw_hazards;
            record_hazard_meta(latest.cmd,
                               (pb.flags & PageBucket::kMultiResource) != 0 ? nullptr
                                                                            : &latest.access,
                               &w.access);
        };
        std::uint64_t waw_min_summary_max = std::numeric_limits<std::uint64_t>::max();
        const bool summarized = gather_with_chunk_summary(
            m_write_index, w.access, false, on_waw_chunk, on_waw_page, waw_min_summary_max);
        eval_waw_entries();
        if (has_any_unknown_writer) {
            for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
                for (const CommandRecord& uw : lane) {
                    if (!covered_by_writers_from(w.access, uw.serial + 1, summarized,
                                                 waw_min_summary_max)) {
                        summary.has_waw = true;
                        summary.latest_waw_producer =
                            std::max(summary.latest_waw_producer, uw.serial);
                        push_waw_serial(uw.serial);
                        ++m_stats.waw_hazards;
                        RecordFirstConsumer(uw.serial, cmd, false, false);
                        record_hazard_meta(uw, nullptr, nullptr);
                    }
                }
            }
        }
        for (std::size_t lane = 0; lane < kTotalLanes; ++lane) {
            for (const CommandRecord& urec : m_unknown_readers[lane]) {
                const std::size_t q = std::min(static_cast<std::size_t>(urec.queue),
                                               CommandHazardSummary::kTrackedQueues - 1);
                const bool need_host = !summary.has_host_dependency && IsHostCommand(urec.kind);
                if (summary.latest_war_by_queue[q] < urec.serial || !summary.has_unknown ||
                    need_host) {
                    if (!covered_by_writers_from(w.access, urec.serial, summarized,
                                                 waw_min_summary_max)) {
                        summary.has_war = true;
                        summary.latest_war_producer =
                            std::max(summary.latest_war_producer, urec.serial);
                        RecordWarByQueue(summary, urec);
                        ++m_stats.war_hazards;
                        record_hazard_meta(urec, nullptr, nullptr);
                    }
                }
            }
        }
        if (!m_partial_write_index.Empty()) {
            std::uint64_t dummy_min = 0;
            (void)gather_with_chunk_summary(m_partial_write_index, w.access, false, on_waw_chunk,
                                            on_waw_page, dummy_min);
            eval_waw_entries();
        }
    }
    if (m_shadow_tracker ||
        (m_oracle_enabled && fast_waw_group != nullptr && fast_waw_group->compressed)) {
        flush_fast_waw();
    }
    if (fast_waw_group != nullptr) {
        summary.waw_producer_count = fast_waw_group->distinct_count;
        summary.waw_producer_hash = fast_waw_group->distinct_hash;
    } else {
        FinalizeDistinctSerials(m_seen_waw_scratch, summary.waw_producer_count,
                                summary.waw_producer_hash);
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

    // 4. Update live physical state: apply proven-full writes (trimming subsumed prior entries) and
    //    possible/partial writes (preserving all earlier partial producers in compact bounded
    //    groups, never discarding earlier ownership on a possible write or uncertain order).
    const std::size_t cmd_lane = LaneForCommand(cmd);
    for (const PendingAccess& w : m_pending_writes) {
        if (w.unknown || w.access.write_certainty != WriteCertainty::ProvenFull) {
            continue;
        }
        const auto trim_subsumed = [&](SpatialIndex& idx) {
            GatherOverlappingEntries(idx, w.access.range, m_trim_scratch);
            for (const std::uint32_t id : m_trim_scratch) {
                const LiveEntry& e = m_entries[id];
                if (!e.active || !e.access.range.Overlaps(w.access.range)) {
                    continue;
                }
                if (WriteSubsumes(w.access, e.access)) {
                    ApplyWriteTrim(id, w.access.range);
                }
            }
        };
        trim_subsumed(m_write_index);
        trim_subsumed(m_partial_write_index);
        trim_subsumed(m_read_index);
    }
    for (const PendingAccess& w : m_pending_writes) {
        if (w.unknown) {
            continue;
        }
        if (w.access.write_certainty == WriteCertainty::PossiblePartial &&
            TryAppendPartialProducerLocked(w.access, cmd)) {
            continue;
        }
        AllocEntry(w.access, cmd);
    }
    if (had_unknown_write) {
        // Contract §18: an unknown write is a conservative possible write; it must NEVER discard
        // known prior live producers or readers, and only replaces dominated same-domain sentinels.
        InsertUnknownWriterSentinelLocked(cmd_lane, cmd);
    }
    // Insert reads (subtracting any bytes overwritten by this command's own proven-full subsuming
    // writes, and trimming strictly subsumed older same-domain/same-queue reads of the same resource).
    std::vector<PhysicalInterval> surviving;
    for (const PendingAccess& r : m_pending_reads) {
        if (r.unknown) {
            InsertUnknownSentinel(m_unknown_readers[cmd_lane], cmd);
            continue;
        }
        surviving.clear();
        surviving.push_back(r.access.range);
        for (const PendingAccess& w : m_pending_writes) {
            if (!w.unknown && WriteSubsumes(w.access, r.access)) {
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
            if (!cmd.ordering_uncertain) {
                GatherOverlappingEntries(m_read_index, piece.range, m_trim_scratch);
                for (const std::uint32_t id : m_trim_scratch) {
                    const LiveEntry& e = m_entries[id];
                    if (!e.active || e.cmd.serial == cmd.serial || e.cmd.domain != cmd.domain ||
                        e.cmd.queue != cmd.queue || e.cmd.ordering_uncertain ||
                        !e.access.range.Overlaps(piece.range)) {
                        continue;
                    }
                    if (ReadSubsumes(piece, e.access)) {
                        ApplyWriteTrim(id, piece.range);
                    }
                }
            }
            AllocEntry(piece, cmd);
        }
    }

    // 5. Register producer for first-consumer distance tracking & transfer/barrier evidence.
    if (!m_pending_writes.empty()) {
        m_writers[cmd.serial] = ProducerTrack{
            .kind = cmd.kind,
            .domain = cmd.domain,
            .tick = cmd.tick,
            .host_seq = cmd.host_seq,
            .retention_tick = cmd.retention_tick,
            .queue = cmd.queue,
            .proven_consumed = false,
            .possible_consumed = false,
            .affected_by_unknown_before_proven = false,
        };
        m_unconsumed_possible_writers.push_back(cmd.serial);
        if (m_unconsumed_possible_writers.size() >
            std::max<std::size_t>(1024, m_writers.size() * 2)) {
            std::erase_if(m_unconsumed_possible_writers, [&](std::uint64_t serial) {
                const std::unordered_map<std::uint64_t, ProducerTrack>::const_iterator it =
                    m_writers.find(serial);
                return it == m_writers.end() || it->second.proven_consumed ||
                       it->second.possible_consumed;
            });
            if (m_unconsumed_possible_writers.capacity() >
                std::max<std::size_t>(2048, m_unconsumed_possible_writers.size() * 4)) {
                std::vector<std::uint64_t>(m_unconsumed_possible_writers.begin(),
                                           m_unconsumed_possible_writers.end())
                    .swap(m_unconsumed_possible_writers);
            }
        }
        if (IsComputeClass(cmd.kind)) {
            ++m_stats.compute_with_writes;
        }
    }
    m_pending_memory_access |= !m_pending_reads.empty() || !m_pending_writes.empty();
    if (IsTransferClass(cmd.kind)) {
        ++m_stats.transfer_commands;
        if (m_last_command.serial && IsTransferClass(m_last_command.kind) &&
            m_last_command.tick == cmd.tick && m_last_command.queue == cmd.queue &&
            m_last_command.mapping_gen == cmd.mapping_gen && m_last_command.pass_id == cmd.pass_id &&
            m_last_command.address_space == cmd.address_space &&
            m_last_command.gpu_mapping_gen == cmd.gpu_mapping_gen && !summary.has_unknown) {
            const bool depends_on_prev =
                summary.latest_raw_producer == m_last_command.serial ||
                summary.latest_war_producer == m_last_command.serial ||
                summary.latest_waw_producer == m_last_command.serial;
            if (depends_on_prev) {
                ++m_stats.adjacent_dependent_transfers;
            } else {
                ++m_stats.adjacent_independent_transfers;
            }
        }
    }

    m_last_command = summary.has_unknown ? CommandRecord{} : cmd;
    m_stats.live_entries = m_live_entry_count;
    m_stats.live_pages = m_write_index.page_count + m_partial_write_index.page_count +
                         m_read_index.page_count + m_write_index.super_buckets.size() +
                         m_partial_write_index.super_buckets.size() +
                         m_read_index.super_buckets.size() + m_write_index.mega_buckets.size() +
                         m_partial_write_index.mega_buckets.size() +
                         m_read_index.mega_buckets.size();
    m_stats.live_large_entries = m_write_index.huge_entries.size() +
                                 m_partial_write_index.huge_entries.size() +
                                 m_read_index.huge_entries.size();
    if ((m_stats.total_commands & 4095) == 0) {
        const std::size_t mem = EstimateMemoryBytesLocked();
        m_stats.memory_bytes = mem;
        if (mem > m_stats.peak_memory_bytes) {
            m_stats.peak_memory_bytes = mem;
        }
    }
    return summary;
}

CommandHazardSummary PhysicalDependencyTracker::EndCommand() {
    TlsRecorderState* tls = GetTlsRecorder(false);
    if (tls == nullptr) {
        return {};
    }
    const std::uint64_t reset_epoch = m_reset_epoch.load(std::memory_order_acquire);
    TlsRecorderState::TrackerSlot* slot = tls->FindSlot(m_instance_id, reset_epoch);
    if (slot == nullptr || slot->stack.empty()) {
        return {};
    }
    TlsRecorderState::LocalRecording frame = std::move(slot->stack.back());
    slot->stack.pop_back();
    const bool release_recorder = slot->stack.empty();
    if (!Enabled()) {
        if (release_recorder) {
            m_recorder_state.fetch_sub(1, std::memory_order_acq_rel);
        }
        TlsRecorderState::Recycle(*slot, std::move(frame));
        return {};
    }

    CommandHazardSummary actual{};
    {
        std::scoped_lock lock{m_mutex};
        if (m_reset_epoch.load(std::memory_order_relaxed) != reset_epoch) {
            TlsRecorderState::Recycle(*slot, std::move(frame));
            return {};
        }
        // Keep the active recording count live until inside m_mutex (the actual serialization
        // point) so no other thread can begin and commit a command concurrently without both
        // commands being classified as interleaved.
        const std::uint64_t end_epoch =
            release_recorder
                ? (m_recorder_state.fetch_sub(1, std::memory_order_acq_rel) >> 16)
                : (m_recorder_state.load(std::memory_order_acquire) >> 16);
        const bool interleaved = frame.interleaved || (end_epoch != frame.start_epoch);
        if (frame.stale_at_begin) {
            ++m_stats.stale_mapping_accesses;
        } else if (frame.command.mapping_gen > m_latest_mapping_gen) {
            m_latest_mapping_gen = frame.command.mapping_gen;
            m_latest_mapping_gen_atomic.store(m_latest_mapping_gen, std::memory_order_release);
        }
        m_active_command = frame.command;
        m_pending_reads.swap(frame.reads);
        m_pending_writes.swap(frame.writes);
        if (frame.min_resource_mapping_gen != 0 &&
            frame.min_resource_mapping_gen < m_latest_mapping_gen) {
            const auto sanitize_stale = [&](std::vector<PendingAccess>& list) {
                for (PendingAccess& item : list) {
                    if (!item.unknown && item.access.resource.mapping_gen != 0 &&
                        item.access.resource.mapping_gen < m_latest_mapping_gen) {
                        item.unknown = true;
                        item.access.range = {};
                    }
                }
            };
            sanitize_stale(m_pending_reads);
            sanitize_stale(m_pending_writes);
        }

        // Serialize completed recordings, never nested helper calls. Overlapping
        // producers lack a proven order and cannot erase earlier ownership.
        m_active_command.serial = ++m_next_serial;
        // A concurrent remap invalidates the proof of complete physical coverage.
        const bool remapped = m_active_command.mapping_gen != 0 &&
                              m_active_command.mapping_gen < m_latest_mapping_gen;
        if (interleaved || remapped) {
            m_active_command.ordering_uncertain = true;
            for (PendingAccess& w : m_pending_writes) {
                w.access.write_certainty = WriteCertainty::PossiblePartial;
            }
            AddUnknownAccessLocked(AccessIntent::ReadWrite, AccessStage::Host, {});
        }
        m_active_command.domain =
            IsHostCommand(m_active_command.kind) ? ExecutionDomain::Host : ExecutionDomain::Gpu;
        if (m_active_command.domain == ExecutionDomain::Host) {
            // Host publications have their own monotonic sequence and domain; never fabricate a GPU
            // submission tick. Retain late publications until a subsequent completion or explicit host prune.
            m_active_command.host_seq = ++m_next_host_seq;
            m_active_command.retention_tick =
                m_active_command.tick == 0
                    ? 0
                    : std::max(m_active_command.tick, m_graphics_completed + 1);
        } else {
            m_active_command.host_seq = 0;
            m_active_command.retention_tick = m_active_command.tick;
        }
        const CommandRecord cmd = m_active_command;
        actual = CommitActiveCommandLocked();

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
                                            const CommandHazardSummary& got,
                                            std::span<const std::uint64_t> got_raw,
                                            std::span<const std::uint64_t> got_waw,
                                            std::uint64_t serial_offset) {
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
                const bool host_mismatch = expected.has_host_dependency != got.has_host_dependency;
                const bool metadata_mismatch = !expected.has_unknown && !got.has_unknown &&
                    (expected.has_alias != got.has_alias ||
                     expected.has_cross_tick != got.has_cross_tick ||
                     expected.has_cross_queue != got.has_cross_queue);
                const bool exact_latest =
                    !got.has_transitive_frontier || got.producer_sets_complete;
                const bool raw_latest_mismatch =
                    exact_latest && expected.latest_raw_producer != got.latest_raw_producer;
                const bool waw_latest_mismatch =
                    exact_latest && expected.latest_waw_producer != got.latest_waw_producer;
                if (host_mismatch || metadata_mismatch || raw_latest_mismatch ||
                    expected.latest_war_producer != got.latest_war_producer ||
                    waw_latest_mismatch ||
                    expected.war_queue_mask != got.war_queue_mask ||
                    expected.latest_war_by_queue != got.latest_war_by_queue) {
                    ++m_stats.oracle_producer_mismatch;
                    mismatch = true;
                } else if (got.has_transitive_frontier) {
                    if (got.producer_sets_complete ||
                        got.raw_producer_count > expected.raw_producer_count ||
                        got.waw_producer_count > expected.waw_producer_count ||
                        !m_oracle.ProducersSubsetOfExpected(got_raw, got_waw, serial_offset)) {
                        ++m_stats.oracle_producer_mismatch;
                        mismatch = true;
                    }
                } else if (!got.producer_sets_complete ||
                           (expected.raw_producer_count != got.raw_producer_count ||
                            expected.raw_producer_hash != got.raw_producer_hash ||
                            expected.waw_producer_count != got.waw_producer_count ||
                            expected.waw_producer_hash != got.waw_producer_hash)) {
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
                    m_oracle_window_start_serial = cmd.serial;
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
                m_shadow_tracker->MarkCurrentOrderingUncertain(cmd.ordering_uncertain);
                m_shadow_tracker->m_graphics_completed = m_graphics_completed;
                m_shadow_tracker->m_next_host_seq =
                    cmd.domain == ExecutionDomain::Host ? (cmd.host_seq - 1) : m_next_host_seq;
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
                const bool cross_window =
                    (actual.has_raw &&
                     (!tested.has_raw ||
                      actual.latest_raw_producer < m_oracle_window_start_serial ||
                      (actual.producer_sets_complete && tested.producer_sets_complete &&
                       actual.raw_producer_count > tested.raw_producer_count))) ||
                    (actual.has_waw &&
                     (!tested.has_waw ||
                      actual.latest_waw_producer < m_oracle_window_start_serial ||
                      (actual.producer_sets_complete && tested.producer_sets_complete &&
                       actual.waw_producer_count > tested.waw_producer_count))) ||
                    (actual.has_war &&
                     (!tested.has_war ||
                      actual.latest_war_producer < m_oracle_window_start_serial ||
                      (actual.war_queue_mask & ~tested.war_queue_mask) != 0));
                if (cross_window) {
                    ++m_stats.oracle_excluded_cross_window;
                }
                CommandRecord shadow_cmd = cmd;
                shadow_cmd.serial = tested.serial;
                const CommandHazardSummary expected =
                    m_oracle.EvaluateAndAppend(shadow_cmd, o_reads, o_writes);
                compare_oracle(expected, tested, m_shadow_tracker->m_seen_raw_scratch,
                               m_shadow_tracker->m_seen_waw_scratch, 0);

                // Independently verify that the full-history tracker (`actual`) is a sound superset
                // of the in-window oracle (`expected`), even on commands with cross-window history.
                const std::uint64_t serial_offset = cmd.serial - tested.serial;
                bool superset_violation =
                    (expected.has_host_dependency && !actual.has_host_dependency) ||
                    (!actual.has_transitive_frontier &&
                     !m_oracle.IncludesProducers(m_seen_raw_scratch, m_seen_waw_scratch,
                                                 serial_offset));
                if (superset_violation) {
                    ++m_stats.oracle_producer_mismatch;
                }
                if (expected.has_raw) {
                    if (!actual.has_raw) {
                        ++m_stats.oracle_missed_raw;
                        superset_violation = true;
                    } else if (actual.latest_raw_producer <
                                   expected.latest_raw_producer + serial_offset ||
                               (actual.producer_sets_complete && expected.producer_sets_complete &&
                                actual.raw_producer_count < expected.raw_producer_count)) {
                        ++m_stats.oracle_producer_mismatch;
                        superset_violation = true;
                    }
                } else if (!cross_window && actual.has_raw) {
                    ++m_stats.oracle_false_pos_raw;
                    superset_violation = true;
                }
                if (expected.has_war) {
                    if (!actual.has_war) {
                        ++m_stats.oracle_missed_war;
                        superset_violation = true;
                    } else if (actual.latest_war_producer <
                                   expected.latest_war_producer + serial_offset ||
                               (actual.war_queue_mask & expected.war_queue_mask) !=
                                   expected.war_queue_mask) {
                        ++m_stats.oracle_producer_mismatch;
                        superset_violation = true;
                    } else {
                        for (std::size_t q = 0; q < CommandHazardSummary::kTrackedQueues; ++q) {
                            if (expected.latest_war_by_queue[q] != 0 &&
                                actual.latest_war_by_queue[q] <
                                    expected.latest_war_by_queue[q] + serial_offset) {
                                ++m_stats.oracle_producer_mismatch;
                                superset_violation = true;
                                break;
                            }
                        }
                    }
                } else if (!cross_window && actual.has_war) {
                    ++m_stats.oracle_false_pos_war;
                    superset_violation = true;
                }
                if (expected.has_waw) {
                    if (!actual.has_waw) {
                        ++m_stats.oracle_missed_waw;
                        superset_violation = true;
                    } else if (actual.latest_waw_producer <
                                   expected.latest_waw_producer + serial_offset ||
                               (actual.producer_sets_complete && expected.producer_sets_complete &&
                                actual.waw_producer_count < expected.waw_producer_count)) {
                        ++m_stats.oracle_producer_mismatch;
                        superset_violation = true;
                    }
                } else if (!cross_window && actual.has_waw) {
                    ++m_stats.oracle_false_pos_waw;
                    superset_violation = true;
                }
                if (superset_violation) {
                    ++m_stats.oracle_mismatches_by_class[class_idx];
                }
            } else {
                const CommandHazardSummary expected =
                    m_oracle.EvaluateAndAppend(cmd, o_reads, o_writes);
                compare_oracle(expected, actual, m_seen_raw_scratch, m_seen_waw_scratch, 0);
            }
        }

        m_pending_reads.clear();
        m_pending_writes.clear();
        m_pending_reads.swap(frame.reads);
        m_pending_writes.swap(frame.writes);
        if (m_publications && m_publications.use_count() > 1) {
            actual.pending_host_publication = true;
            actual.producer_sets_complete = false;
            m_last_command = {};
        }
    }
    // Reacquire the TLS slot because m_shadow_tracker->BeginCommand() may append to tls->slots
    // and reallocate its storage while the outer slot pointer was held.
    if (TlsRecorderState::TrackerSlot* current_slot = tls->FindSlot(m_instance_id, reset_epoch);
        current_slot != nullptr) {
        TlsRecorderState::Recycle(*current_slot, std::move(frame));
    }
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
    if (!m_pending_memory_access) {
        ++m_stats.barriers_without_hazard;
    }
    m_pending_memory_access = false;
    m_last_command = {};
}

void PhysicalDependencyTracker::RecordMappingChange(std::uint64_t new_mapping_gen) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    ++m_stats.total_commands;
    ++m_stats.commands_by_class[static_cast<std::size_t>(CommandClass::MappingChange)];
    ++m_stats.mapping_changes;
    m_last_command = {};
    if (new_mapping_gen > m_latest_mapping_gen) {
        m_latest_mapping_gen = new_mapping_gen;
        m_latest_mapping_gen_atomic.store(m_latest_mapping_gen, std::memory_order_release);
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
    m_last_command = {};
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
    for (std::size_t q = 0; q < kMaxLifetimeQueues; ++q) {
        life.retire_point.ticks[q] = std::max(life.retire_point.ticks[q], retire_point.ticks[q]);
    }
    if (!life.has_retired_version || version > life.retired_version) {
        life.retired_version = version;
        life.has_retired_version = true;
    }
    // Insert in retirement order, independent of hash table traversal during pruning.
    if (m_retired_versions.empty()) {
        m_retired_versions.resize(kRetiredSlots);
    }
    const ResourceKey key{domain, id};
    m_retired_versions[ResourceKeyHash{}(key) % kRetiredSlots] =
        RetiredVersion{key, life.retired_version};
    if (!life.queued) {
        if (!life.untracked_queue && life.newest_version <= life.retired_version &&
            life.last_use.IsSatisfiedBy(completed_point) &&
            life.retire_point.IsSatisfiedBy(completed_point)) {
            m_resource_life.erase(key);
        } else {
            life.queued = true;
            m_pending_retirements.push_back(key);
        }
    }
}

std::vector<PhysicalDependencyTracker::LiveSpanOwner>
PhysicalDependencyTracker::QueryLiveProducers(const PhysicalInterval& range) {
    std::scoped_lock lock{m_mutex};
    std::vector<LiveSpanOwner> out;
    if (!range.Valid()) {
        return out;
    }
    const auto collect_writers = [&](SpatialIndex& idx) {
        GatherOverlappingEntries(idx, range, m_query_scratch);
        for (const std::uint32_t id : m_query_scratch) {
            const LiveEntry& e = m_entries[id];
            if (!e.active || !e.access.range.Overlaps(range)) {
                continue;
            }
            if (e.group_id != kNoGroup) {
                const PartialGroup& g = m_partial_groups[e.group_id];
                for (const PartialMember& m : g.members) {
                    CommandRecord mrec = e.cmd;
                    mrec.serial = m.serial;
                    mrec.tick = m.tick;
                    mrec.pass_id = m.pass_id;
                    mrec.kind = m.kind;
                    out.push_back(LiveSpanOwner{
                        .range = e.access.range,
                        .cmd = mrec,
                        .resource = e.access.resource,
                        .subresource = e.access.subresource,
                        .write_certainty = e.access.write_certainty,
                        .stage = e.access.stage,
                        .transitive_frontier = g.compressed,
                    });
                }
            } else {
                out.push_back(LiveSpanOwner{
                    .range = e.access.range,
                    .cmd = e.cmd,
                    .resource = e.access.resource,
                    .subresource = e.access.subresource,
                    .write_certainty = e.access.write_certainty,
                    .stage = e.access.stage,
                });
            }
        }
    };
    collect_writers(m_write_index);
    collect_writers(m_partial_write_index);
    for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
        for (const CommandRecord& writer : lane) {
            out.push_back({.range = range, .cmd = writer,
                           .write_certainty = WriteCertainty::PossiblePartial, .unknown = true});
        }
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
            .write_certainty = e.access.write_certainty,
            .stage = e.access.stage,
        });
    }
    for (const std::vector<CommandRecord>& lane : m_unknown_readers) {
        for (const CommandRecord& reader : lane) {
            out.push_back({.range = range, .cmd = reader, .unknown = true});
        }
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

void PhysicalDependencyTracker::IndexTick(std::uint32_t id, QueueId queue, std::uint64_t tick) {
    const std::size_t q = static_cast<std::size_t>(queue);
    if (tick == 0 || q >= kMaxLifetimeQueues) {
        return;
    }
    TickIndex& index = m_entries_by_tick[q];
    std::vector<std::uint32_t>& ids = !index.empty() && index.rbegin()->first == tick
                                          ? index.rbegin()->second : index[tick];
    m_entries[id].tick_slot = static_cast<std::uint32_t>(ids.size());
    ids.push_back(id);
}

void PhysicalDependencyTracker::SetPruneOnComplete(bool enabled) {
    std::scoped_lock lock{m_mutex};
    if (PruneOnCompleteEnabled() == enabled) {
        return;
    }
    for (TickIndex& index : m_entries_by_tick) {
        index.clear();
    }
    if (enabled) {
        for (std::uint32_t id = 0; id < m_entries.size(); ++id) {
            if (m_entries[id].active) {
                IndexTick(id, RetentionQueueForCommand(m_entries[id].cmd),
                          EntryIndexedTickLocked(m_entries[id]));
            }
        }
    }
    m_prune_on_complete.store(enabled, std::memory_order_relaxed);
}

bool PhysicalDependencyTracker::IsEntryCompletedLocked(
    const LiveEntry& e, const TimelinePoint& completed) const noexcept {
    if (e.group_id == kNoGroup) {
        return IsCommandCompleted(e.cmd, completed);
    }
    const std::size_t q = static_cast<std::size_t>(RetentionQueueForCommand(e.cmd));
    if (q >= kMaxLifetimeQueues) {
        return false;
    }
    const std::uint64_t done_tick = completed.ticks[q];
    const PartialGroup& g = m_partial_groups[e.group_id];
    if (g.compressed &&
        (g.compressed_indefinite_tick || g.compressed_max_tick == 0 ||
         done_tick < g.compressed_max_tick)) {
        return false;
    }
    const bool is_host = e.cmd.domain == ExecutionDomain::Host;
    for (const PartialMember& m : g.members) {
        const std::uint64_t rt = is_host ? m.retention_tick : m.tick;
        if (rt == 0 || done_tick < rt) {
            return false;
        }
    }
    return true;
}

template <typename CompressedDoneFn, typename MemberDoneFn>
std::size_t PhysicalDependencyTracker::PrunePartialGroupByLocked(
    std::uint32_t entry_id, CompressedDoneFn&& compressed_done, MemberDoneFn&& member_done) {
    LiveEntry& e = m_entries[entry_id];
    const QueueId rq = RetentionQueueForCommand(e.cmd);
    const bool is_host = e.cmd.domain == ExecutionDomain::Host;
    PartialGroup& g = m_partial_groups[e.group_id];
    std::size_t removed = 0;
    UnlinkTickLocked(entry_id, rq, g.indexed_tick);
    if (g.compressed && compressed_done(g)) {
        if (g.compressed_has_host && m_compressed_host_group_count > 0) {
            --m_compressed_host_group_count;
        }
        g.compressed = false;
        g.compressed_indefinite_tick = false;
        g.compressed_indefinite_host = false;
        g.compressed_has_host = false;
        g.compressed_mixed_tick = false;
        g.compressed_mixed_pass = false;
        g.compressed_max_tick = 0;
        g.compressed_max_host_seq = 0;
        if (m_compressed_group_count > 0) {
            --m_compressed_group_count;
        }
        ++removed;
    }
    std::size_t out = 0;
    std::uint64_t min_tick =
        (g.compressed && !g.compressed_indefinite_tick) ? g.compressed_max_tick : 0;
    bool any_unconsumed = false;
    for (std::size_t i = 0; i < g.members.size(); ++i) {
        const PartialMember& m = g.members[i];
        if (member_done(m, is_host)) {
            DecrementSerialRef(m_live_writer_serials, m.serial, true);
            m_writers.erase(m.serial);
            ++removed;
            continue;
        }
        if (out != i) {
            g.members[out] = m;
        }
        ++out;
        any_unconsumed |= m.unconsumed;
        const std::uint64_t rt = is_host ? m.retention_tick : m.tick;
        if (rt != 0 && (min_tick == 0 || rt < min_tick)) {
            min_tick = rt;
        }
    }
    g.members.resize(out);
    if (g.members.empty() && !g.compressed) {
        g.indexed_tick = 0;
        FreeEntry(entry_id);
        return removed;
    }
    if (!g.members.empty()) {
        const PartialMember& newest = g.members.back();
        e.cmd.serial = newest.serial;
        e.cmd.tick = newest.tick;
        e.cmd.host_seq = newest.host_seq;
        e.cmd.retention_tick = newest.retention_tick;
        e.cmd.pass_id = newest.pass_id;
        e.cmd.kind = newest.kind;
    }
    e.unconsumed = any_unconsumed;
    g.indexed_tick = min_tick;
    if (removed != 0) {
        RefreshPartialGroupSummary(g);
    }
    if (m_prune_on_complete.load(std::memory_order_relaxed)) {
        IndexTick(entry_id, rq, g.indexed_tick);
    }
    if (removed != 0) {
        MarkEntryDirty(entry_id);
    }
    return removed;
}

std::size_t PhysicalDependencyTracker::PrunePartialGroupLocked(std::uint32_t entry_id,
                                                               const TimelinePoint& completed) {
    LiveEntry& e = m_entries[entry_id];
    if (!e.active || e.group_id == kNoGroup) {
        return 0;
    }
    const std::size_t q = static_cast<std::size_t>(RetentionQueueForCommand(e.cmd));
    if (q >= kMaxLifetimeQueues) {
        return 0;
    }
    const std::uint64_t done_tick = completed.ticks[q];
    return PrunePartialGroupByLocked(
        entry_id,
        [done_tick](const PartialGroup& g) noexcept {
            return !g.compressed_indefinite_tick && g.compressed_max_tick != 0 &&
                   g.compressed_max_tick <= done_tick;
        },
        [done_tick](const PartialMember& m, bool is_host) noexcept {
            const std::uint64_t rt = is_host ? m.retention_tick : m.tick;
            return rt != 0 && rt <= done_tick;
        });
}

std::size_t PhysicalDependencyTracker::PrunePartialGroupHostLocked(
    std::uint32_t entry_id, std::uint64_t completed_host_seq) {
    LiveEntry& e = m_entries[entry_id];
    if (!e.active || e.group_id == kNoGroup || e.cmd.domain != ExecutionDomain::Host) {
        return 0;
    }
    return PrunePartialGroupByLocked(
        entry_id,
        [completed_host_seq](const PartialGroup& g) noexcept {
            return !g.compressed_indefinite_host && g.compressed_max_host_seq != 0 &&
                   g.compressed_max_host_seq <= completed_host_seq;
        },
        [completed_host_seq](const PartialMember& m, bool) noexcept {
            return m.host_seq != 0 && m.host_seq <= completed_host_seq;
        });
}

void PhysicalDependencyTracker::CollectRetiredResources(const TimelinePoint& completed) {
    std::scoped_lock lock{m_mutex};
    CollectRetiredResourcesLocked(completed);
}

void PhysicalDependencyTracker::CollectRetiredResourcesLocked(const TimelinePoint& completed) {
    std::erase_if(m_pending_retirements, [&](const ResourceKey& key) {
        const decltype(m_resource_life)::iterator it = m_resource_life.find(key);
        if (it == m_resource_life.end()) {
            return true;
        }
        ResourceLife& life = it->second;
        if (life.newest_version > life.retired_version) {
            life.queued = false;
            return true;
        }
        if (life.untracked_queue || !life.last_use.IsSatisfiedBy(completed) ||
            !life.retire_point.IsSatisfiedBy(completed)) {
            return false;
        }
        m_resource_life.erase(it);
        return true;
    });
    if (m_pending_retirements.empty() && m_pending_retirements.capacity() > 4096) {
        std::vector<ResourceKey>{}.swap(m_pending_retirements);
    }
    if (m_resource_life.empty() && m_resource_life.bucket_count() > 4096) {
        decltype(m_resource_life){}.swap(m_resource_life);
    }
}

std::size_t PhysicalDependencyTracker::PruneCompleted(const TimelinePoint& completed) {
    if (!Enabled()) {
        return 0;
    }
    std::scoped_lock lock{m_mutex};
    ++m_stats.prune_calls;
    m_graphics_completed = std::max(m_graphics_completed, completed.Get(QueueId::Graphics));
    if (m_oracle_enabled) {
        m_oracle.PruneCompleted(completed);
        if (m_shadow_tracker) {
            m_shadow_tracker->PruneCompleted(completed);
        }
    }
    std::size_t pruned = 0;
    const auto is_done = [&](const CommandRecord& rec) noexcept -> bool {
        return IsCommandCompleted(rec, completed);
    };
    // When the entire frontier is complete, discard the spatial indices together.
    // Tick-zero and untracked queues never qualify, even if the tick index is empty.
    const bool indexed = PruneOnCompleteEnabled();
    bool drain = indexed && m_live_entry_count != 0;
    for (std::size_t q = 0; drain && q < kMaxLifetimeQueues; ++q) {
        const TickIndex& index = m_entries_by_tick[q];
        drain = index.empty() || index.rbegin()->first <= completed.ticks[q];
    }
    if (drain && std::all_of(m_entries.begin(), m_entries.end(), [&](const LiveEntry& e) {
            return !e.active || IsEntryCompletedLocked(e, completed);
        })) {
        pruned = m_live_entry_count;
        // Unknown accesses have their own lifetime and are processed below.
        ClearIndexedEntries();
        std::erase_if(m_writers, [&](const std::pair<const std::uint64_t, ProducerTrack>& p) {
            if (p.second.domain == ExecutionDomain::Host) {
                return p.second.retention_tick != 0 &&
                       completed.Get(QueueId::Graphics) >= p.second.retention_tick;
            }
            const std::size_t q = static_cast<std::size_t>(p.second.queue);
            return p.second.tick != 0 && q < kMaxLifetimeQueues &&
                   p.second.tick <= completed.ticks[q];
        });
    } else if (indexed) {
        for (std::size_t q = 0; q < kMaxLifetimeQueues; ++q) {
            TickIndex& index = m_entries_by_tick[q];
            while (!index.empty() && index.begin()->first <= completed.ticks[q]) {
                const TickIndex::iterator bucket_it = index.begin();
                if (bucket_it->second.empty()) {
                    index.erase(bucket_it);
                    continue;
                }
                const std::uint32_t id = bucket_it->second.back();
                const LiveEntry& e = m_entries[id];
                if (!e.active) {
                    bucket_it->second.pop_back();
                    continue;
                }
                if (e.group_id != kNoGroup && !IsEntryCompletedLocked(e, completed)) {
                    pruned += PrunePartialGroupLocked(id, completed);
                } else {
                    if (e.group_id != kNoGroup) {
                        for (const PartialMember& m : m_partial_groups[e.group_id].members) {
                            m_writers.erase(m.serial);
                        }
                    } else {
                        m_writers.erase(e.cmd.serial);
                    }
                    FreeEntry(id);
                    ++pruned;
                }
            }
        }
    } else {
        for (std::uint32_t id = 0; id < static_cast<std::uint32_t>(m_entries.size()); ++id) {
            const LiveEntry& e = m_entries[id];
            if (!e.active) {
                continue;
            }
            if (IsEntryCompletedLocked(e, completed)) {
                if (e.group_id != kNoGroup) {
                    for (const PartialMember& m : m_partial_groups[e.group_id].members) {
                        m_writers.erase(m.serial);
                    }
                } else {
                    m_writers.erase(e.cmd.serial);
                }
                FreeEntry(id);
                ++pruned;
            } else if (e.group_id != kNoGroup) {
                pruned += PrunePartialGroupLocked(id, completed);
            }
        }
    }
    for (std::vector<CommandRecord>& lane : m_unknown_writers) {
        std::erase_if(lane, [&](const CommandRecord& uw) {
            if (!is_done(uw)) {
                return false;
            }
            m_unknown_writer_serials.erase(uw.serial);
            if (!m_live_writer_serials.contains(uw.serial)) {
                m_writers.erase(uw.serial);
            }
            ++pruned;
            return true;
        });
    }
    for (std::vector<CommandRecord>& lane : m_unknown_readers) {
        std::erase_if(lane, [&](const CommandRecord& ur) {
            if (!is_done(ur)) {
                return false;
            }
            ++pruned;
            return true;
        });
    }
    CollectRetiredResourcesLocked(completed);
    m_stats.pruned_entries += pruned;
    if (m_live_entry_count == 0 && m_entries.capacity() > 65536) {
        std::vector<LiveEntry>{}.swap(m_entries);
        std::vector<std::uint32_t>{}.swap(m_free_entries);
        for (TickIndex& index : m_entries_by_tick) {
            index.clear();
        }
    }
    if (m_writers.empty()) {
        m_unconsumed_possible_writers.clear();
        if (m_unconsumed_possible_writers.capacity() > 2048) {
            std::vector<std::uint64_t>{}.swap(m_unconsumed_possible_writers);
        }
        if (m_writers.bucket_count() > 4096) {
            std::unordered_map<std::uint64_t, ProducerTrack>{}.swap(m_writers);
        }
    } else if (m_unconsumed_possible_writers.size() >
               std::max<std::size_t>(1024, m_writers.size() * 2)) {
        std::erase_if(m_unconsumed_possible_writers, [&](std::uint64_t serial) {
            const std::unordered_map<std::uint64_t, ProducerTrack>::const_iterator it =
                m_writers.find(serial);
            return it == m_writers.end() || it->second.proven_consumed ||
                   it->second.possible_consumed;
        });
        if (m_unconsumed_possible_writers.capacity() >
            std::max<std::size_t>(2048, m_unconsumed_possible_writers.size() * 4)) {
            std::vector<std::uint64_t>(m_unconsumed_possible_writers.begin(),
                                       m_unconsumed_possible_writers.end())
                .swap(m_unconsumed_possible_writers);
        }
    }
    m_stats.live_entries = m_live_entry_count;
    m_stats.live_pages = m_write_index.page_count + m_partial_write_index.page_count +
                         m_read_index.page_count + m_write_index.super_buckets.size() +
                         m_partial_write_index.super_buckets.size() +
                         m_read_index.super_buckets.size() + m_write_index.mega_buckets.size() +
                         m_partial_write_index.mega_buckets.size() +
                         m_read_index.mega_buckets.size();
    m_stats.live_large_entries = m_write_index.huge_entries.size() +
                                 m_partial_write_index.huge_entries.size() +
                                 m_read_index.huge_entries.size();
    return pruned;
}

std::size_t PhysicalDependencyTracker::PruneHostCompleted(std::uint64_t completed_host_seq) {
    if (!Enabled() || completed_host_seq == 0) {
        return 0;
    }
    std::scoped_lock lock{m_mutex};
    ++m_stats.prune_calls;
    if (m_oracle_enabled) {
        m_oracle.PruneHostCompleted(completed_host_seq);
        if (m_shadow_tracker) {
            m_shadow_tracker->PruneHostCompleted(completed_host_seq);
        }
    }
    std::size_t pruned = 0;
    for (std::uint32_t id = 0; id < static_cast<std::uint32_t>(m_entries.size()); ++id) {
        const LiveEntry& e = m_entries[id];
        if (!e.active || e.cmd.domain != ExecutionDomain::Host) {
            continue;
        }
        if (e.group_id != kNoGroup) {
            pruned += PrunePartialGroupHostLocked(id, completed_host_seq);
        } else if (e.cmd.host_seq != 0 && e.cmd.host_seq <= completed_host_seq) {
            m_writers.erase(e.cmd.serial);
            FreeEntry(id);
            ++pruned;
        }
    }
    std::erase_if(m_unknown_writers[kHostLane], [&](const CommandRecord& uw) {
        if (uw.host_seq == 0 || uw.host_seq > completed_host_seq) {
            return false;
        }
        m_unknown_writer_serials.erase(uw.serial);
        if (!m_live_writer_serials.contains(uw.serial)) {
            m_writers.erase(uw.serial);
        }
        ++pruned;
        return true;
    });
    std::erase_if(m_unknown_readers[kHostLane], [&](const CommandRecord& ur) {
        if (ur.host_seq == 0 || ur.host_seq > completed_host_seq) {
            return false;
        }
        ++pruned;
        return true;
    });
    m_stats.pruned_entries += pruned;
    m_stats.live_entries = m_live_entry_count;
    return pruned;
}

void PhysicalDependencyTracker::RecordFrameSample() {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lock{m_mutex};
    ++m_frame_counter;
    const bool take_sample =
        (m_frame_counter == 15 || m_frame_counter == 30 || m_frame_counter == 60 ||
         m_frame_counter == 90 || m_frame_counter == 120 ||
         (m_frame_counter > 120 && (m_frame_counter % 60) == 0));
    if (take_sample && m_frame_samples.size() < 64) {
        const std::size_t mem = EstimateMemoryBytesLocked();
        if (mem > m_stats.peak_memory_bytes) {
            m_stats.peak_memory_bytes = mem;
        }
        m_frame_samples.push_back(FrameMemorySample{
            .frame = m_frame_counter,
            .live_entries = m_live_entry_count,
            .memory_bytes = mem,
        });
    }
}

std::size_t PhysicalDependencyTracker::EstimateMemoryBytesLocked() const noexcept {
    constexpr std::size_t kTreeNodeOverhead = 32;
    constexpr std::size_t kHashNodeOverhead = 16;
    std::size_t bytes = 0;
    bytes += m_pending_retirements.capacity() * sizeof(ResourceKey);
    bytes += m_entries.capacity() * sizeof(LiveEntry);
    bytes += m_free_entries.capacity() * sizeof(std::uint32_t);
    bytes += m_partial_groups.capacity() * sizeof(PartialGroup);
    bytes += m_free_partial_groups.capacity() * sizeof(std::uint32_t);
    for (const PartialGroup& g : m_partial_groups) {
        bytes += g.members.capacity() * sizeof(PartialMember) +
                 g.serials.capacity() * sizeof(std::uint64_t);
    }
    for (const TickIndex& index : m_entries_by_tick) {
        for (const auto& [tick, ids] : index) {
            bytes += sizeof(TickIndex::value_type) + 3 * sizeof(void*) +
                     ids.capacity() * sizeof(std::uint32_t);
        }
    }
    bytes += m_pending_reads.capacity() * sizeof(PendingAccess);
    bytes += m_pending_writes.capacity() * sizeof(PendingAccess);
    bytes += m_query_scratch.capacity() * sizeof(std::uint32_t);
    bytes += m_trim_scratch.capacity() * sizeof(std::uint32_t);
    bytes += m_seen_raw_scratch.capacity() * sizeof(std::uint64_t);
    bytes += m_seen_waw_scratch.capacity() * sizeof(std::uint64_t);

    const auto index_bytes = [&](const SpatialIndex& idx) noexcept -> std::size_t {
        std::size_t b = idx.huge_entries.capacity() * sizeof(std::uint32_t);
        for (const auto& [chunk_key, chunk] : idx.page_chunks) {
            (void)chunk_key;
            b += sizeof(std::pair<const std::uint64_t, PageChunk>) + kTreeNodeOverhead;
            b += chunk.serials.capacity() * sizeof(std::uint64_t) +
                 chunk.slot_page_off.capacity() * sizeof(std::uint8_t) +
                 chunk.buckets.capacity() * sizeof(PageBucket);
            for (const PageBucket& pb : chunk.buckets) {
                b += pb.serials.capacity() * sizeof(std::uint64_t) +
                     pb.entries.capacity() * sizeof(std::uint32_t);
            }
        }
        for (const auto& [k, vec] : idx.super_buckets) {
            (void)k;
            b += sizeof(std::pair<const std::uint64_t, std::vector<std::uint32_t>>) +
                 kTreeNodeOverhead + vec.capacity() * sizeof(std::uint32_t);
        }
        for (const auto& [k, vec] : idx.mega_buckets) {
            (void)k;
            b += sizeof(std::pair<const std::uint64_t, std::vector<std::uint32_t>>) +
                 kTreeNodeOverhead + vec.capacity() * sizeof(std::uint32_t);
        }
        return b;
    };
    bytes += index_bytes(m_write_index);
    bytes += index_bytes(m_partial_write_index);
    bytes += index_bytes(m_read_index);

    bytes += m_live_writer_serials.size() *
             (sizeof(std::pair<const std::uint64_t, LiveSerialRef>) + kTreeNodeOverhead);
    for (const std::map<std::uint64_t, LiveSerialRef>& rmap : m_live_reader_serials_by_lane) {
        bytes += rmap.size() *
                 (sizeof(std::pair<const std::uint64_t, LiveSerialRef>) + kTreeNodeOverhead);
    }
    for (const std::vector<CommandRecord>& lane : m_unknown_writers) {
        bytes += lane.capacity() * sizeof(CommandRecord);
    }
    for (const std::vector<CommandRecord>& lane : m_unknown_readers) {
        bytes += lane.capacity() * sizeof(CommandRecord);
    }
    if (!m_unknown_writer_serials.empty()) {
        bytes += m_unknown_writer_serials.bucket_count() * sizeof(void*) +
                 m_unknown_writer_serials.size() * (sizeof(std::uint64_t) + kHashNodeOverhead);
    }
    if (!m_writers.empty()) {
        bytes += m_writers.bucket_count() * sizeof(void*) +
                 m_writers.size() *
                     (sizeof(std::pair<const std::uint64_t, ProducerTrack>) + kHashNodeOverhead);
    }
    bytes += m_unconsumed_possible_writers.capacity() * sizeof(std::uint64_t);
    if (!m_resource_life.empty()) {
        bytes += m_resource_life.bucket_count() * sizeof(void*) +
                 m_resource_life.size() *
                     (sizeof(std::pair<const ResourceKey, ResourceLife>) + kHashNodeOverhead);
    }
    bytes += m_retired_versions.capacity() * sizeof(RetiredVersion);
    return bytes;
}

std::size_t PhysicalDependencyTracker::EstimateMemoryBytes() const {
    std::scoped_lock lock{m_mutex};
    return EstimateMemoryBytesLocked();
}

DependencyStats PhysicalDependencyTracker::GetStats() const {
    std::scoped_lock lock{m_mutex};
    DependencyStats stats = m_stats;
    stats.memory_bytes = EstimateMemoryBytesLocked();
    if (stats.memory_bytes > stats.peak_memory_bytes) {
        stats.peak_memory_bytes = stats.memory_bytes;
    }
    return stats;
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
        "live_entries %zu (peak %zu, pages %zu, large %zu, mem %.1f KiB, peak_mem %.1f KiB)\n"
        "  invariants: mapping_changes %llu, stale_mapping %llu, retires %llu, "
        "lifetime_violations %llu, stale_version %llu\n"
        "  lot3/4 readiness (diagnostic upper bounds): first_conflicts %llu (possible_unknown %llu), "
        "compute_writes %llu (confirmed: first_read %llu, first_waw %llu, immediate %llu, "
        "delayed %llu, avg_intervening_cmds %.2f, same_sub %llu, cross_sub %llu; "
        "possible_unknown: first_read %llu, first_waw %llu, confirmed_after_unknown %llu), "
        "transfers %llu (adj_indep_upper_bound %llu, adj_dep %llu), "
        "barriers %llu (no_access_since_previous_upper_bound %llu)\n",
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
        static_cast<double>(s.memory_bytes) / 1024.0,
        static_cast<double>(s.peak_memory_bytes) / 1024.0,
        static_cast<unsigned long long>(s.mapping_changes),
        static_cast<unsigned long long>(s.stale_mapping_accesses),
        static_cast<unsigned long long>(s.resource_retirements),
        static_cast<unsigned long long>(s.lifetime_violations),
        static_cast<unsigned long long>(s.stale_version_accesses),
        static_cast<unsigned long long>(s.first_consumers_recorded),
        static_cast<unsigned long long>(s.possible_first_consumers_recorded),
        static_cast<unsigned long long>(s.compute_with_writes),
        static_cast<unsigned long long>(s.compute_first_read_consumer),
        static_cast<unsigned long long>(s.compute_first_waw_consumer),
        static_cast<unsigned long long>(s.compute_immediate_consumer),
        static_cast<unsigned long long>(s.compute_delayed_consumer),
        s.compute_delayed_consumer != 0
            ? static_cast<double>(s.compute_independent_cmds_sum) /
                  static_cast<double>(s.compute_delayed_consumer)
            : 0.0,
        static_cast<unsigned long long>(s.compute_same_submission_consumer),
        static_cast<unsigned long long>(s.compute_cross_submission_consumer),
        static_cast<unsigned long long>(s.compute_possible_first_read_consumer),
        static_cast<unsigned long long>(s.compute_possible_first_waw_consumer),
        static_cast<unsigned long long>(s.compute_confirmed_after_unknown),
        static_cast<unsigned long long>(s.transfer_commands),
        static_cast<unsigned long long>(s.adjacent_independent_transfers),
        static_cast<unsigned long long>(s.adjacent_dependent_transfers),
        static_cast<unsigned long long>(s.barriers_total),
        static_cast<unsigned long long>(s.barriers_without_hazard));
    out += buf;

    if (s.prune_calls != 0) {
        std::snprintf(buf, sizeof(buf), "  pruning: calls %llu, pruned_entries %llu\n",
                      static_cast<unsigned long long>(s.prune_calls),
                      static_cast<unsigned long long>(s.pruned_entries));
        out += buf;
    }
    {
        std::scoped_lock lock{m_mutex};
        if (!m_frame_samples.empty()) {
            out += "  memory plateau:";
            for (const FrameMemorySample& smp : m_frame_samples) {
                std::snprintf(buf, sizeof(buf), " f%llu=(entries=%zu,mem=%.1fKiB)",
                              static_cast<unsigned long long>(smp.frame), smp.live_entries,
                              static_cast<double>(smp.memory_bytes) / 1024.0);
                out += buf;
            }
            out += '\n';
        }
    }

    if (s.oracle_checked_commands != 0) {
        const std::uint64_t exact_full_checks =
            s.oracle_checked_commands >= s.oracle_excluded_cross_window
                ? s.oracle_checked_commands - s.oracle_excluded_cross_window
                : 0;
        std::snprintf(
            buf, sizeof(buf),
            "  oracle check: commands %llu (in_window_exact %llu, cross_window_superset %llu, "
            "window_resets %llu), missed (RAW %llu, WAR %llu, WAW %llu), "
            "false_pos (RAW %llu, WAR %llu, WAW %llu), producer_mismatch %llu\n",
            static_cast<unsigned long long>(s.oracle_checked_commands),
            static_cast<unsigned long long>(exact_full_checks),
            static_cast<unsigned long long>(s.oracle_excluded_cross_window),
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
std::mutex g_tracker_mutex;
PhysicalDependencyTracker* g_active_dependency_tracker = nullptr;
} // namespace

std::string ActiveDependencyReport() {
    std::scoped_lock lock{g_tracker_mutex};
    return g_active_dependency_tracker && g_active_dependency_tracker->Enabled()
               ? g_active_dependency_tracker->FormatReport()
               : std::string{};
}

void SetActiveDependencyTracker(PhysicalDependencyTracker* tracker) noexcept {
    std::scoped_lock lock{g_tracker_mutex};
    g_active_dependency_tracker = tracker;
}

void ClearActiveDependencyTracker(PhysicalDependencyTracker* expected) noexcept {
    std::scoped_lock lock{g_tracker_mutex};
    if (g_active_dependency_tracker == expected) {
        g_active_dependency_tracker = nullptr;
    }
}

} // namespace VideoCommon::Coherence
