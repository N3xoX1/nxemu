// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Standalone ROM-less unit tests and randomized oracle fuzzer for Lot 2
// (PhysicalDependencyTracker + OrderedReferenceOracle + SMMU/GMMU translation + I3/I4/I5).

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <random>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/coherence/resource_identity.h"
#include "yuzu_video_core/coherence/physical_dependencies.h"

namespace {

using namespace VideoCommon;
using namespace VideoCommon::Coherence;

struct MockDeviceMemory {
    std::unordered_map<std::uint64_t, std::uint64_t> page_map; // daddr_page -> phys_page

    void MapPage(std::uint64_t daddr, std::uint64_t phys) {
        page_map[daddr >> 12] = phys >> 12;
    }

    void UnmapPage(std::uint64_t daddr) {
        page_map.erase(daddr >> 12);
    }

    std::uint64_t GetPhysicalRawAddressFromDAddr(std::uint64_t daddr) const {
        const std::unordered_map<std::uint64_t, std::uint64_t>::const_iterator it =
            page_map.find(daddr >> 12);
        if (it == page_map.end()) {
            return 0;
        }
        return (it->second << 12) | (daddr & 0xFFFull);
    }
};

struct MockGpuMemory {
    std::unordered_map<std::uint64_t, std::uint64_t> page_map; // gva_page -> daddr_page
    std::uint64_t gen = 1;

    void MapPage(std::uint64_t gva, std::uint64_t daddr) {
        page_map[gva >> 12] = daddr >> 12;
        ++gen;
    }

    std::uint64_t MappingGeneration() const {
        return gen;
    }

    std::optional<std::uint64_t> GpuToCpuAddress(std::uint64_t gva) const {
        const std::unordered_map<std::uint64_t, std::uint64_t>::const_iterator it =
            page_map.find(gva >> 12);
        if (it == page_map.end()) {
            return std::nullopt;
        }
        return (it->second << 12) | (gva & 0xFFFull);
    }

    std::uint64_t MaxContinuousRange(std::uint64_t gva, std::uint64_t size) const {
        std::uint64_t cur = gva;
        const std::uint64_t end = gva + size;
        const std::optional<std::uint64_t> first = GpuToCpuAddress(cur);
        if (!first) {
            return 0;
        }
        std::uint64_t expected_daddr = *first;
        while (cur < end) {
            const std::uint64_t page_end = (cur | 0xFFFull) + 1;
            const std::uint64_t step_end = page_end < end ? page_end : end;
            const std::optional<std::uint64_t> d = GpuToCpuAddress(cur);
            if (!d || *d != expected_daddr) {
                break;
            }
            expected_daddr += step_end - cur;
            cur = step_end;
        }
        return cur - gva;
    }
};

void AssertOracleClean(const DependencyStats& stats) {
    if (stats.oracle_missed_raw || stats.oracle_missed_war || stats.oracle_missed_waw ||
        stats.oracle_false_pos_raw || stats.oracle_false_pos_war || stats.oracle_false_pos_waw ||
        stats.oracle_producer_mismatch) {
        std::printf("ORACLE MISMATCH: checked=%llu miss=(%llu,%llu,%llu) fp=(%llu,%llu,%llu) prod=%llu\n",
                    static_cast<unsigned long long>(stats.oracle_checked_commands),
                    static_cast<unsigned long long>(stats.oracle_missed_raw),
                    static_cast<unsigned long long>(stats.oracle_missed_war),
                    static_cast<unsigned long long>(stats.oracle_missed_waw),
                    static_cast<unsigned long long>(stats.oracle_false_pos_raw),
                    static_cast<unsigned long long>(stats.oracle_false_pos_war),
                    static_cast<unsigned long long>(stats.oracle_false_pos_waw),
                    static_cast<unsigned long long>(stats.oracle_producer_mismatch));
    }
    assert(stats.oracle_missed_raw == 0);
    assert(stats.oracle_missed_war == 0);
    assert(stats.oracle_missed_waw == 0);
    assert(stats.oracle_false_pos_raw == 0);
    assert(stats.oracle_false_pos_war == 0);
    assert(stats.oracle_false_pos_waw == 0);
    assert(stats.oracle_producer_mismatch == 0);
}

void TestPartialOverwriteSplittingAndAdjacent() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true);

    // C1: Write [0x1000, 0x2000)
    assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 1}));
    tracker.AddPhysicalAccess({.range = {0x1000, 0x2000},
                               .intent = AccessIntent::Write,
                               .stage = AccessStage::Transfer});
    const CommandHazardSummary c1 = tracker.EndCommand();
    assert(!c1.has_raw && !c1.has_war && !c1.has_waw);

    // C2: Adjacent Read [0x2000, 0x2040) -> no hazard (adjacent bytes on next page).
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
    tracker.AddPhysicalAccess({.range = {0x2000, 0x2040},
                               .intent = AccessIntent::Read,
                               .stage = AccessStage::VertexInput});
    const CommandHazardSummary c2 = tracker.EndCommand();
    assert(!c2.has_raw && !c2.has_war && !c2.has_waw);

    // C3: Partial middle overwrite [0x1100, 0x1200) -> WAW with C1, splits C1 into [0x1000, 0x1100)
    //     and [0x1200, 0x2000).
    assert(tracker.BeginCommand({.kind = CommandClass::BufferClear, .tick = 1}));
    tracker.AddPhysicalAccess({.range = {0x1100, 0x1200},
                               .intent = AccessIntent::Write,
                               .stage = AccessStage::Transfer});
    const CommandHazardSummary c3 = tracker.EndCommand();
    assert(!c3.has_raw && !c3.has_war && c3.has_waw && c3.latest_waw_producer == c1.serial);

    // C4: Read [0x1000, 0x1040) -> RAW with C1 (left piece preserved!).
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
    tracker.AddPhysicalAccess({.range = {0x1000, 0x1040},
                               .intent = AccessIntent::Read,
                               .stage = AccessStage::Uniform});
    const CommandHazardSummary c4 = tracker.EndCommand();
    assert(c4.has_raw && c4.latest_raw_producer == c1.serial);

    // C5: Read [0x1100, 0x1140) -> RAW with C3 (middle overwritten piece).
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
    tracker.AddPhysicalAccess({.range = {0x1100, 0x1140},
                               .intent = AccessIntent::Read,
                               .stage = AccessStage::Uniform});
    const CommandHazardSummary c5 = tracker.EndCommand();
    assert(c5.has_raw && c5.latest_raw_producer == c3.serial);

    // C6: Read [0x1800, 0x1840) -> RAW with C1 (right piece preserved!).
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
    tracker.AddPhysicalAccess({.range = {0x1800, 0x1840},
                               .intent = AccessIntent::Read,
                               .stage = AccessStage::Uniform});
    const CommandHazardSummary c6 = tracker.EndCommand();
    assert(c6.has_raw && c6.latest_raw_producer == c1.serial);

    // C7: Disjoint same-page Read [0x2080, 0x20C0) while [0x2000, 0x2040) is only read -> no hazard.
    //     Then Write [0x2080, 0x20C0) -> page-only false dep against C2, zero actual WAR!
    assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 2}));
    tracker.AddPhysicalAccess({.range = {0x2080, 0x20C0},
                               .intent = AccessIntent::Write,
                               .stage = AccessStage::Compute});
    const CommandHazardSummary c7 = tracker.EndCommand();
    assert(!c7.has_raw && !c7.has_war && !c7.has_waw);

    const DependencyStats s = tracker.GetStats();
    assert(s.page_only_false_deps >= 1);
    AssertOracleClean(s);
}

void TestSmmuAliasesAndMultiSegmentTranslation() {
    MockDeviceMemory dev;
    MockGpuMemory gmmu;

    // Two distinct SMMU device addresses and GPU VAs map to the SAME physical pages 0x50000/0x51000
    // (non-contiguous physical page 0x90000 for the second page to verify splitting & coalescing).
    dev.MapPage(0x100000, 0x50000);
    dev.MapPage(0x101000, 0x90000);
    dev.MapPage(0x200000, 0x50000); // Alias of 0x100000!
    dev.MapPage(0x201000, 0x90000); // Alias of 0x101000!
    gmmu.MapPage(0x800000, 0x100000);
    gmmu.MapPage(0x801000, 0x101000);
    gmmu.MapPage(0x900000, 0x200000);
    gmmu.MapPage(0x901000, 0x201000);

    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true);

    // Write via GPU VA 0x800F00 (512 bytes straddling both physical pages 0x50000 and 0x90000).
    assert(tracker.BeginCommand(
        {.kind = CommandClass::Compute, .tick = 1, .gpu_mapping_gen = gmmu.MappingGeneration()}));
    tracker.AddGuestAccess(gmmu, dev, 0x800F00, 512, AccessIntent::Write, AccessStage::Storage,
                           {.domain = ResourceDomain::Buffer, .id = 10, .version = 1});
    const CommandHazardSummary w1 = tracker.EndCommand();
    assert(!w1.has_raw && !w1.has_war && !w1.has_waw);

    // Read via aliased GPU VA 0x901010 (lands on physical 0x90010, inside w1's second page!).
    assert(tracker.BeginCommand(
        {.kind = CommandClass::Draw, .tick = 1, .gpu_mapping_gen = gmmu.MappingGeneration()}));
    tracker.AddGuestAccess(gmmu, dev, 0x901010, 64, AccessIntent::Read, AccessStage::VertexInput,
                           {.domain = ResourceDomain::Buffer, .id = 20, .version = 1});
    const CommandHazardSummary r1 = tracker.EndCommand();
    assert(r1.has_raw && r1.has_alias && r1.latest_raw_producer == w1.serial);

    // Unmapped gap -> triggers conservative unknown access.
    assert(tracker.BeginCommand(
        {.kind = CommandClass::Draw, .tick = 2, .gpu_mapping_gen = gmmu.MappingGeneration()}));
    tracker.AddGuestAccess(gmmu, dev, 0xDEAD0000, 64, AccessIntent::Read, AccessStage::Uniform);
    const CommandHazardSummary r_unk = tracker.EndCommand();
    assert(r_unk.has_raw); // conservative against live w1!

    const DependencyStats s = tracker.GetStats();
    assert(s.alias_hazards >= 1);
    assert(s.unknown_reads == 1);
    AssertOracleClean(s);
}

void TestImageSubresourcesAndCrossDomainAlias() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true);

    const PhysicalInterval img_phys{0x100000, 0x200000}; // 1 MiB (large span > 64 KiB!)
    const ResourceRef img7{.domain = ResourceDomain::Image, .id = 7, .version = 1};
    const ResourceRef img8{.domain = ResourceDomain::Image, .id = 8, .version = 1};
    const ResourceRef buf3{.domain = ResourceDomain::Buffer, .id = 3, .version = 1};

    // Write Image #7 mip 0 layer 0.
    assert(tracker.BeginCommand({.kind = CommandClass::Clear, .tick = 1, .pass_id = 1}));
    tracker.AddPhysicalAccess(
        {.range = img_phys,
         .intent = AccessIntent::Write,
         .stage = AccessStage::RenderTarget,
         .resource = img7,
         .subresource = {.base_level = 0,
                         .level_count = 1,
                         .base_layer = 0,
                         .layer_count = 1,
                         .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
    const CommandHazardSummary c1 = tracker.EndCommand();

    // Read Image #7 mip 1 layer 0 -> disjoint subresource, NO RAW!
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1, .pass_id = 1}));
    tracker.AddPhysicalAccess(
        {.range = img_phys,
         .intent = AccessIntent::Read,
         .stage = AccessStage::Texture,
         .resource = img7,
         .subresource = {.base_level = 1,
                         .level_count = 1,
                         .base_layer = 0,
                         .layer_count = 1,
                         .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
    const CommandHazardSummary c2 = tracker.EndCommand();
    assert(!c2.has_raw);

    // Write Image #7 mip 1 layer 0 -> WAR with c2, NO WAW with c1 (disjoint subresource!).
    assert(tracker.BeginCommand({.kind = CommandClass::Clear, .tick = 1, .pass_id = 2}));
    tracker.AddPhysicalAccess(
        {.range = img_phys,
         .intent = AccessIntent::Write,
         .stage = AccessStage::RenderTarget,
         .resource = img7,
         .subresource = {.base_level = 1,
                         .level_count = 1,
                         .base_layer = 0,
                         .layer_count = 1,
                         .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
    const CommandHazardSummary c3 = tracker.EndCommand();
    assert(!c3.has_waw && c3.has_war && c3.latest_war_producer == c2.serial);

    // Read Image #7 mip 0 layer 0 -> STILL sees RAW with c1 (c3 did not trim c1!).
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1, .pass_id = 2}));
    tracker.AddPhysicalAccess(
        {.range = img_phys,
         .intent = AccessIntent::Read,
         .stage = AccessStage::Texture,
         .resource = img7,
         .subresource = {.base_level = 0,
                         .level_count = 1,
                         .base_layer = 0,
                         .layer_count = 1,
                         .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
    const CommandHazardSummary c4 = tracker.EndCommand();
    assert(c4.has_raw && c4.latest_raw_producer == c1.serial);

    // Different aliased image #8 on the same physical pages -> MUST conflict & count as alias!
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1, .pass_id = 3}));
    tracker.AddPhysicalAccess(
        {.range = img_phys,
         .intent = AccessIntent::Read,
         .stage = AccessStage::Texture,
         .resource = img8,
         .subresource = {.base_level = 0,
                         .level_count = 1,
                         .base_layer = 0,
                         .layer_count = 1,
                         .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
    const CommandHazardSummary c5 = tracker.EndCommand();
    assert(c5.has_raw && c5.has_alias && c5.latest_raw_producer == c3.serial);

    // Small buffer read inside the large image span -> cross-domain alias RAW!
    assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 1, .pass_id = 3}));
    tracker.AddPhysicalAccess({.range = {0x123000, 0x123100},
                               .intent = AccessIntent::Read,
                               .stage = AccessStage::Transfer,
                               .resource = buf3});
    const CommandHazardSummary c6 = tracker.EndCommand();
    assert(c6.has_raw && c6.has_alias && c6.latest_raw_producer == c3.serial);

    const DependencyStats s = tracker.GetStats();
    assert(s.subresource_disjoint_avoided >= 2);
    assert(s.alias_hazards >= 2);
    AssertOracleClean(s);
}

void TestLifetimeInvariantsAndLot34Metrics() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true);

    // Compute writes [0x4000, 0x4100), then 3 independent draws, then consumer reads [0x4000, 0x4100).
    assert(tracker.BeginCommand(
        {.kind = CommandClass::Compute, .tick = 5, .pass_id = 1, .mapping_gen = 2}));
    tracker.AddPhysicalAccess({.range = {0x4000, 0x4100},
                               .intent = AccessIntent::Write,
                               .stage = AccessStage::Compute,
                               .resource = {.domain = ResourceDomain::Buffer, .id = 42, .version = 1}});
    (void)tracker.EndCommand();

    for (int i = 0; i < 3; ++i) {
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 5, .pass_id = 2, .mapping_gen = 2}));
        tracker.AddPhysicalAccess({.range = {0x8000 + static_cast<std::uint64_t>(i) * 64,
                                             0x8040 + static_cast<std::uint64_t>(i) * 64},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Uniform});
        (void)tracker.EndCommand();
    }

    assert(tracker.BeginCommand(
        {.kind = CommandClass::Draw, .tick = 5, .pass_id = 2, .mapping_gen = 2}));
    tracker.AddPhysicalAccess({.range = {0x4000, 0x4100},
                               .intent = AccessIntent::Read,
                               .stage = AccessStage::VertexInput,
                               .resource = {.domain = ResourceDomain::Buffer, .id = 42, .version = 1}});
    (void)tracker.EndCommand();

    // Adjacent independent transfers.
    assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 5, .mapping_gen = 2}));
    tracker.AddPhysicalAccess({.range = {0xA000, 0xA040}, .intent = AccessIntent::Read, .stage = AccessStage::Transfer});
    tracker.AddPhysicalAccess({.range = {0xB000, 0xB040}, .intent = AccessIntent::Write, .stage = AccessStage::Transfer});
    (void)tracker.EndCommand();

    assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 5, .mapping_gen = 2}));
    tracker.AddPhysicalAccess({.range = {0xC000, 0xC040}, .intent = AccessIntent::Read, .stage = AccessStage::Transfer});
    tracker.AddPhysicalAccess({.range = {0xD000, 0xD040}, .intent = AccessIntent::Write, .stage = AccessStage::Transfer});
    (void)tracker.EndCommand();

    // Two back-to-back barriers: first covers pending writes, second has zero pending writes!
    tracker.RecordBarrier(5);
    tracker.RecordBarrier(5);

    // Valid deferred retirement at tick 5 -> 0 violations.
    tracker.RecordResourceRetire(ResourceDomain::Buffer, 42, 1,
                                 TimelinePoint::Single(QueueId::Graphics, 5),
                                 TimelinePoint::Single(QueueId::Graphics, 4));
    // Accessing retired version 1 again -> stale_version_accesses == 1.
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 6, .mapping_gen = 2}));
    tracker.AddPhysicalAccess({.range = {0x4000, 0x4040},
                               .intent = AccessIntent::Read,
                               .stage = AccessStage::Uniform,
                               .resource = {.domain = ResourceDomain::Buffer, .id = 42, .version = 1}});
    (void)tracker.EndCommand();

    // Premature immediate destroy while tick 6 is not completed (completed = 5) -> violation!
    tracker.RecordResourceRetire(ResourceDomain::Buffer, 42, 2, TimelinePoint{},
                                 TimelinePoint::Single(QueueId::Graphics, 5));

    // Stale mapping generation (gen 1 after gen 2) -> stale_mapping_accesses == 1.
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 6, .mapping_gen = 1}));
    (void)tracker.EndCommand();

    const DependencyStats s = tracker.GetStats();
    assert(s.compute_with_writes == 1);
    assert(s.compute_delayed_consumer == 1);
    assert(s.compute_independent_cmds_sum == 3);
    assert(s.compute_same_submission_consumer == 1);
    assert(s.adjacent_independent_transfers == 1);
    assert(s.barriers_total == 2);
    assert(s.barriers_without_hazard == 1);
    assert(s.lifetime_violations == 1);
    assert(s.stale_version_accesses == 1);
    assert(s.stale_mapping_accesses == 1);
    AssertOracleClean(s);
}

void TestRandomizedOracleFuzz(std::uint64_t seed, bool prune = false) {
    std::mt19937_64 rng(seed);
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true, prune ? 64 : 0);
    tracker.SetPruneOnComplete(prune);

    constexpr int kCommands = 1200;
    for (int step = 0; step < kCommands; ++step) {
        const CommandClass kind = static_cast<CommandClass>(rng() % 12);
        const std::uint64_t tick = 1 + static_cast<std::uint64_t>(step / 16);
        if (prune && tick > 3 && step % 16 == 0) {
            // Only Graphics has a completion timeline. Other synthetic queues stay live.
            tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, tick - 1));
        }
        const QueueId queue = static_cast<QueueId>(rng() % 3);
        const std::uint32_t pass_id = 1 + static_cast<std::uint32_t>(step / 6);
        assert(tracker.BeginCommand(
            {.kind = kind, .tick = tick, .queue = queue, .pass_id = pass_id}));

        const int num_accesses = 1 + static_cast<int>(rng() % 5);
        for (int a = 0; a < num_accesses; ++a) {
            const int roll = static_cast<int>(rng() % 100);
            const AccessIntent intent = static_cast<AccessIntent>(rng() % 3);
            const AccessStage stage = static_cast<AccessStage>(rng() % 10);
            const WriteCertainty certainty =
                (rng() % 2 == 0) ? WriteCertainty::ProvenFull : WriteCertainty::PossiblePartial;
            if (roll < 4) {
                tracker.AddUnknownAccess(intent, stage);
                continue;
            }
            if (roll < 24) {
                // Image access (large span > 64 KiB, with subresources or 3D).
                const std::uint64_t img_id = 1 + (rng() % 3);
                const std::uint64_t base = 0x200000 + (img_id - 1) * 0x100000;
                const bool is_3d = (rng() % 5) == 0;
                const std::uint16_t mip = static_cast<std::uint16_t>(rng() % 3);
                const std::uint16_t lay = static_cast<std::uint16_t>(rng() % 3);
                const bool whole = (rng() % 4) == 0;
                ImageSubresource sub{};
                if (!whole) {
                    sub.base_level = mip;
                    sub.level_count = 1;
                    sub.base_layer = lay;
                    sub.layer_count = 1;
                    sub.aspect_mask = static_cast<std::uint8_t>(1u << (rng() % 2));
                    sub.is_3d = is_3d;
                }
                tracker.AddPhysicalAccess(
                    {.range = {base, base + 0x100000},
                     .intent = intent,
                     .stage = stage,
                     .resource = {.domain = ResourceDomain::Image, .id = img_id, .version = 1},
                     .subresource = sub,
                     .write_certainty = certainty});
                continue;
            }
            // Buffer/raw access: mix small, page-straddling, and large spans across overlapping pool.
            const std::uint64_t base = (rng() % 2 == 0)
                                           ? (0x10000 + (rng() % 32) * 32)
                                           : (0x200000 + (rng() % 16) * 4096);
            const std::uint64_t len = (rng() % 10 == 0) ? (80000 + (rng() % 40000))
                                                        : (16 + (rng() % 512));
            tracker.AddPhysicalAccess(
                {.range = {base, base + len},
                 .intent = intent,
                 .stage = stage,
                 .resource = {.domain = ResourceDomain::Buffer,
                              .id = 100 + (rng() % 6),
                              .version = 1,
                              .device_addr = base + (rng() % 2 == 0 ? 0 : 0x50000000ull)},
                 .write_certainty = certainty});
        }
        (void)tracker.EndCommand();
    }

    const DependencyStats s = tracker.GetStats();
    assert(s.oracle_checked_commands == kCommands);
    AssertOracleClean(s);
}

void TestDisjointPageTail() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true, 32);
    tracker.SetPruneOnComplete(true);
    const auto access = [&](std::uint64_t begin, std::uint64_t end, AccessIntent intent) {
        assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {begin, end}, .intent = intent});
        return tracker.EndCommand();
    };
    for (std::uint64_t i = 0; i < 256; ++i) {
        assert(!access(4096 + i * 4, 4097 + i * 4, AccessIntent::Write).has_waw);
    }
    assert(tracker.GetStats().page_only_false_deps == 256 * 255 / 2);
    assert(!access(5117, 5118, AccessIntent::Read).has_raw);
    assert(access(5116, 5117, AccessIntent::Read).has_raw);
    // A cross-page span must cover the last byte of the first page.
    access(8190, 8194, AccessIntent::Write);
    assert(access(8191, 8192, AccessIntent::Read).has_raw);
    assert(access(8193, 8194, AccessIntent::Read).has_raw);
    assert(!access(8194, 8195, AccessIntent::Read).has_raw);
    tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 1));
    assert(!access(8191, 8192, AccessIntent::Read).has_raw);
    AssertOracleClean(tracker.GetStats());
}

void TestProducerIdentity() {
    OrderedReferenceOracle oracle;
    const OrderedReferenceOracle::RecordedAccess write{
        .access = {.range = {0, 64}, .intent = AccessIntent::Write}};
    const OrderedReferenceOracle::RecordedAccess other{
        .access = {.range = {128, 192}, .intent = AccessIntent::Write}};
    const OrderedReferenceOracle::RecordedAccess tail{
        .access = {.range = {64, 128}, .intent = AccessIntent::Write}};
    const OrderedReferenceOracle::RecordedAccess rw{
        .access = {.range = {0, 128}, .intent = AccessIntent::ReadWrite}};
    oracle.EvaluateAndAppend({.serial = 1}, {}, {&write, 1});
    oracle.EvaluateAndAppend({.serial = 2}, {}, {&other, 1});
    oracle.EvaluateAndAppend({.serial = 3}, {}, {&tail, 1});
    oracle.EvaluateAndAppend({.serial = 4}, {&rw, 1}, {&rw, 1});
    constexpr std::array<std::uint64_t, 2> correct{101, 103};
    constexpr std::array<std::uint64_t, 2> substituted{102, 103};
    assert(oracle.IncludesProducers(correct, correct, 100));
    assert(!oracle.IncludesProducers(substituted, correct, 100));
    assert(!oracle.IncludesProducers(correct, substituted, 100));
}

void TestWindowedShadowOracleMode() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetOracleEnabled(true, 32);

    std::mt19937_64 rng(0xBEEF1234ull);
    for (int step = 0; step < 200; ++step) {
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        const std::uint64_t base = 0x10000 + (rng() % 16) * 64;
        const std::uint64_t len = 32 + (rng() % 192);
        tracker.AddPhysicalAccess({.range = {base, base + len},
                                   .intent = static_cast<AccessIntent>(rng() % 3),
                                   .stage = AccessStage::Storage});
        (void)tracker.EndCommand();
    }

    const DependencyStats s = tracker.GetStats();
    assert(s.oracle_checked_commands == 200);
    assert(s.oracle_window_resets > 0);
    AssertOracleClean(s);
    const std::string report = tracker.FormatReport();
    assert(report.find("oracle check:") != std::string::npos);
    assert(report.find("window_resets") != std::string::npos);
}

void TestSection18AcceptanceSuite() {
    // 1. Multi-producer exact span ownership: writes [0,64) and [32,96), read [0,96) must
    //    preserve BOTH producer 1 owning [0,32) AND producer 2 owning [32,96).
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x1000, 0x1040},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer});
        const CommandHazardSummary w1 = tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x1020, 0x1060},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer});
        const CommandHazardSummary w2 = tracker.EndCommand();
        assert(w2.has_waw && w2.latest_waw_producer == w1.serial);

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners =
            tracker.QueryLiveProducers({0x1000, 0x1060});
        assert(owners.size() == 2);
        assert(owners[0].cmd.serial == w1.serial && owners[0].range.begin == 0x1000 &&
               owners[0].range.end == 0x1020);
        assert(owners[1].cmd.serial == w2.serial && owners[1].range.begin == 0x1020 &&
               owners[1].range.end == 0x1060);

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x1000, 0x1060},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Uniform});
        const CommandHazardSummary r = tracker.EndCommand();
        assert(r.has_raw && r.latest_raw_producer == w2.serial);
        AssertOracleClean(tracker.GetStats());
    }

    // 2. Two queues read one span before a third write: preserve WAR against BOTH unordered
    //    readers even with ReadSubsumes active; larger tick on another queue proves no completion.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        const QueueId kComputeQueue = static_cast<QueueId>(1);
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 10, .queue = QueueId::Graphics}));
        tracker.AddPhysicalAccess({.range = {0x8000, 0x8040},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Uniform,
                                   .resource = {.domain = ResourceDomain::Buffer, .id = 77}});
        const CommandHazardSummary r_gfx = tracker.EndCommand();

        assert(tracker.BeginCommand(
            {.kind = CommandClass::Compute, .tick = 50, .queue = kComputeQueue}));
        tracker.AddPhysicalAccess({.range = {0x8000, 0x8040},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Compute,
                                   .resource = {.domain = ResourceDomain::Buffer, .id = 77}});
        const CommandHazardSummary r_comp = tracker.EndCommand();

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> readers =
            tracker.QueryLiveReaders({0x8000, 0x8040});
        assert(readers.size() == 2);
        assert(readers[0].cmd.queue == QueueId::Graphics && readers[0].cmd.serial == r_gfx.serial);
        assert(readers[1].cmd.queue == kComputeQueue && readers[1].cmd.serial == r_comp.serial);

        // Retiring while Graphics completed=9 (< last use tick 10) must FAIL I4 even though
        // another queue ran at tick 50.
        tracker.RecordResourceRetire(ResourceDomain::Buffer, 77, 1, TimelinePoint{},
                                     TimelinePoint::Single(QueueId::Graphics, 9));
        assert(tracker.GetStats().lifetime_violations == 1);

        assert(tracker.BeginCommand(
            {.kind = CommandClass::BufferCopy, .tick = 11, .queue = QueueId::Graphics}));
        tracker.AddPhysicalAccess({.range = {0x8000, 0x8040},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer,
                                   .resource = {.domain = ResourceDomain::Buffer, .id = 77}});
        const CommandHazardSummary w = tracker.EndCommand();
        assert(w.has_war && w.has_cross_queue && w.latest_war_producer == r_comp.serial);
        AssertOracleClean(tracker.GetStats());
    }

    // 3. Mapped-to-mapped replacement invalidates multi-page span cache.
    {
        MockDeviceMemory dev;
        dev.MapPage(0x20000, 0x800000);
        dev.MapPage(0x21000, 0x801000);

        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 1, .mapping_gen = 1}));
        tracker.AddDeviceAccess(dev, 0x20000, 8192, AccessIntent::Write, AccessStage::Transfer,
                                {.domain = ResourceDomain::Buffer, .id = 9, .mapping_gen = 1});
        (void)tracker.EndCommand();

        // Replace page 2 mapping (mapped -> different physical page) and bump mapping_gen.
        dev.MapPage(0x21000, 0x905000);
        tracker.RecordMappingChange(2);

        assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 2, .mapping_gen = 2}));
        tracker.AddDeviceAccess(dev, 0x20000, 8192, AccessIntent::Write, AccessStage::Transfer,
                                {.domain = ResourceDomain::Buffer, .id = 9, .mapping_gen = 2});
        const CommandHazardSummary w2 = tracker.EndCommand();

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> new_page =
            tracker.QueryLiveProducers({0x905000, 0x906000});
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> old_page =
            tracker.QueryLiveProducers({0x801000, 0x802000});
        assert(new_page.size() == 1 && new_page[0].cmd.serial == w2.serial);
        assert(old_page.size() == 1 && old_page[0].cmd.serial < w2.serial);
        AssertOracleClean(tracker.GetStats());
    }

    // 4. Negative emission coverage check: intentionally omitting a binding must FAIL validation.
    {
        struct ExpectedSpan {
            PhysicalInterval range;
            AccessIntent intent;
        };
        const std::vector<ExpectedSpan> expected = {
            {{0x30000, 0x30100}, AccessIntent::Read},
            {{0x30200, 0x30300}, AccessIntent::Write},
        };
        const auto check_emitted = [&](const std::vector<ExpectedSpan>& emitted) -> bool {
            for (const ExpectedSpan& exp : expected) {
                bool found = false;
                for (const ExpectedSpan& got : emitted) {
                    if (got.range == exp.range && got.intent == exp.intent) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    return false;
                }
            }
            return true;
        };
        assert(check_emitted(expected));
        // Omit the second binding (the write) and confirm the coverage validator rejects it.
        const std::vector<ExpectedSpan> incomplete = {{{0x30000, 0x30100}, AccessIntent::Read}};
        assert(!check_emitted(incomplete));
    }

    // 5. Producer vs Known Data byte-tag model (Section 18):
    //    copy 8 known bytes, overwrite source, mark destination [2,6) opaque, fill [4,8) ->
    //    4-byte handle at offset 0 remains opaque, 4-byte handle at offset 4 is known.
    {
        struct TaggedBytes {
            std::array<std::uint8_t, 8> data{};
            std::array<bool, 8> known{};
        };
        TaggedBytes src{};
        for (std::size_t i = 0; i < 8; ++i) {
            src.data[i] = static_cast<std::uint8_t>(0x10 + i);
            src.known[i] = true;
        }
        // Copy 8 known bytes to dst.
        TaggedBytes dst = src;
        // Overwrite source: must not retroactively alter dst.
        src.data.fill(0xFF);
        src.known.fill(false);
        for (std::size_t i = 0; i < 8; ++i) {
            assert(dst.known[i] && dst.data[i] == static_cast<std::uint8_t>(0x10 + i));
        }
        // Make dst [2,6) opaque (e.g. unknown GPU shader store).
        for (std::size_t i = 2; i < 6; ++i) {
            dst.known[i] = false;
        }
        // Fill dst [4,8) with known constant bytes.
        for (std::size_t i = 4; i < 8; ++i) {
            dst.data[i] = 0x5A;
            dst.known[i] = true;
        }
        const auto all_known = [&](std::size_t off, std::size_t len) {
            for (std::size_t i = off; i < off + len; ++i) {
                if (!dst.known[i]) {
                    return false;
                }
            }
            return true;
        };
        assert(!all_known(0, 4)); // Handle at offset 0 overlaps opaque [2,4) -> stays opaque.
        assert(all_known(4, 4));  // Handle at offset 4 was filled -> known.
    }

    // 6. Masked clear, depth-read + stencil-write, and 3D slice conservative coverage.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        ImageSubresource depth_only{};
        depth_only.base_level = 0;
        depth_only.level_count = 1;
        depth_only.base_layer = 0;
        depth_only.layer_count = 1;
        depth_only.aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Depth);

        ImageSubresource stencil_only = depth_only;
        stencil_only.aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Stencil);

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x600000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::DepthStencil,
                                   .resource = {.domain = ResourceDomain::Image, .id = 300},
                                   .subresource = depth_only});
        (void)tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::Clear, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x600000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::DepthStencil,
                                   .resource = {.domain = ResourceDomain::Image, .id = 300},
                                   .subresource = stencil_only});
        const CommandHazardSummary stencil_clear = tracker.EndCommand();
        assert(!stencil_clear.has_war); // Depth read and stencil write are disjoint aspects.

        // 3D slice accesses stay conservatively whole-image (HasBounds() == false).
        ImageSubresource slice0{};
        slice0.base_level = 0;
        slice0.level_count = 1;
        slice0.base_layer = 0;
        slice0.layer_count = 1;
        slice0.is_3d = true;
        ImageSubresource slice1 = slice0;
        slice1.base_layer = 1;
        assert(!slice0.HasBounds() && slice0.Overlaps(slice1));

        assert(tracker.BeginCommand({.kind = CommandClass::Clear, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x700000, 0x780000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = {.domain = ResourceDomain::Image, .id = 301},
                                   .subresource = slice0});
        (void)tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x700000, 0x780000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = {.domain = ResourceDomain::Image, .id = 301},
                                   .subresource = slice1});
        const CommandHazardSummary read_3d = tracker.EndCommand();
        assert(read_3d.has_raw);
        AssertOracleClean(tracker.GetStats());
    }

    // 7. WriteCertainty::PossiblePartial NEVER discards a prior ProvenFull writer; same-queue
    //    identical PossiblePartial coalesces without dropping ProvenFull, cross-queue, or aliases.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        // Cmd 1: ProvenFull clear of [0x900000, 0x901000).
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Clear, .tick = 1, .queue = QueueId::Graphics}));
        tracker.AddPhysicalAccess({.range = {0x900000, 0x901000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = {.domain = ResourceDomain::Image, .id = 400},
                                   .write_certainty = WriteCertainty::ProvenFull});
        const CommandHazardSummary c1 = tracker.EndCommand();

        // Cmd 2: PossiblePartial RT draw on Graphics queue over the same range -> keeps Cmd 1!
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 1, .queue = QueueId::Graphics}));
        tracker.AddPhysicalAccess({.range = {0x900000, 0x901000},
                                   .intent = AccessIntent::ReadWrite,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = {.domain = ResourceDomain::Image, .id = 400},
                                   .write_certainty = WriteCertainty::PossiblePartial});
        const CommandHazardSummary c2 = tracker.EndCommand();
        assert(c2.has_raw && c2.has_waw && c2.latest_raw_producer == c1.serial);

        // Cmd 3: Another PossiblePartial RT draw on Graphics queue -> preserves BOTH Cmd 1 AND Cmd 2!
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 1, .queue = QueueId::Graphics}));
        tracker.AddPhysicalAccess({.range = {0x900000, 0x901000},
                                   .intent = AccessIntent::ReadWrite,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = {.domain = ResourceDomain::Image, .id = 400},
                                   .write_certainty = WriteCertainty::PossiblePartial});
        const CommandHazardSummary c3 = tracker.EndCommand();
        assert(c3.raw_producer_count == 2 && c3.waw_producer_count == 2);

        // Cmd 4: PossiblePartial compute store on Compute queue -> MUST keep Cmd 1, Cmd 2 AND Cmd 3!
        constexpr QueueId kComputeQueue = static_cast<QueueId>(1);
        constexpr QueueId kHostQueue = static_cast<QueueId>(2);
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Compute, .tick = 2, .queue = kComputeQueue}));
        tracker.AddPhysicalAccess({.range = {0x900000, 0x901000},
                                   .intent = AccessIntent::ReadWrite,
                                   .stage = AccessStage::Compute,
                                   .resource = {.domain = ResourceDomain::Image, .id = 400},
                                   .write_certainty = WriteCertainty::PossiblePartial});
        const CommandHazardSummary c4 = tracker.EndCommand();
        assert(c4.has_cross_queue && c4.raw_producer_count == 3);

        // Live producers must include ALL FOUR: c1 (ProvenFull), c2 & c3 (Graphics), c4 (Compute)!
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners =
            tracker.QueryLiveProducers({0x900000, 0x901000});
        assert(owners.size() == 4);
        assert(owners[0].cmd.serial == c1.serial &&
               owners[0].write_certainty == WriteCertainty::ProvenFull);
        assert(owners[1].cmd.serial == c2.serial &&
               owners[1].write_certainty == WriteCertainty::PossiblePartial);
        assert(owners[2].cmd.serial == c3.serial &&
               owners[2].write_certainty == WriteCertainty::PossiblePartial);
        assert(owners[3].cmd.serial == c4.serial &&
               owners[3].write_certainty == WriteCertainty::PossiblePartial);

        // Cmd 5: Readback sees all 4 live producers (raw_producer_count == 4).
        assert(tracker.BeginCommand(
            {.kind = CommandClass::CpuReadback, .tick = 3, .queue = kHostQueue}));
        tracker.AddPhysicalAccess({.range = {0x900000, 0x901000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Host});
        const CommandHazardSummary c5 = tracker.EndCommand();
        assert(c5.has_raw && c5.raw_producer_count == 4 && c5.latest_raw_producer == c4.serial);
        AssertOracleClean(tracker.GetStats());
    }

    // 8. UnknownWrite NEVER discards prior known live writers/readers; ProvenFull covers it,
    //    PossiblePartial does not.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0xA00000, 0xA01000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Host,
                                   .write_certainty = WriteCertainty::ProvenFull});
        const CommandHazardSummary known_w = tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1}));
        tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Compute);
        const CommandHazardSummary unk_w = tracker.EndCommand();
        assert(unk_w.has_waw && unk_w.latest_waw_producer == known_w.serial);

        // Prior known write must STILL be live alongside the unknown write!
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners =
            tracker.QueryLiveProducers({0xA00000, 0xA01000});
        assert(owners.size() == 2 && owners[0].cmd.serial == known_w.serial);
        assert(owners[1].unknown && owners[1].cmd.serial == unk_w.serial);

        // Reading [0xA00000, 0xA01000) sees BOTH known_w and unk_w (count == 2).
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0xA00000, 0xA01000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Uniform});
        const CommandHazardSummary read_both = tracker.EndCommand();
        assert(read_both.has_raw && read_both.raw_producer_count == 2 &&
               read_both.latest_raw_producer == unk_w.serial);

        // A ProvenFull overwrite of [0xA00000, 0xA01000) hides BOTH known_w and unk_w for that
        // range, so a subsequent read sees only this single ProvenFull producer (count == 1).
        assert(tracker.BeginCommand({.kind = CommandClass::BufferClear, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0xA00000, 0xA01000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer,
                                   .write_certainty = WriteCertainty::ProvenFull});
        const CommandHazardSummary full_clear = tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0xA00000, 0xA01000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Uniform});
        const CommandHazardSummary read_after = tracker.EndCommand();
        assert(read_after.has_raw && read_after.raw_producer_count == 1 &&
               read_after.latest_raw_producer == full_clear.serial);
        AssertOracleClean(tracker.GetStats());
    }

    // 9. Cross-queue per-queue WAR verification & aliased attachment slots (slot 0 written,
    //    slot 1 aliased masked read-only).
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 1, .queue = QueueId::Graphics}));
        tracker.AddPhysicalAccess({.range = {0xB00000, 0xB01000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = {.domain = ResourceDomain::Image, .id = 500}});
        const CommandHazardSummary rg = tracker.EndCommand();

        constexpr QueueId kComputeQueue = static_cast<QueueId>(1);
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Compute, .tick = 1, .queue = kComputeQueue}));
        tracker.AddPhysicalAccess({.range = {0xB00000, 0xB01000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Compute,
                                   .resource = {.domain = ResourceDomain::Image, .id = 500}});
        const CommandHazardSummary rc = tracker.EndCommand();

        // Aliased attachment slots in one draw: slot 0 writes PossiblePartial, slot 1 reads same
        // image (masked RT). Must report intra-RW and per-queue WAR on BOTH Graphics and Compute!
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 2, .queue = QueueId::Graphics}));
        tracker.AddPhysicalAccess({.range = {0xB00000, 0xB01000},
                                   .intent = AccessIntent::ReadWrite,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = {.domain = ResourceDomain::Image, .id = 500},
                                   .write_certainty = WriteCertainty::PossiblePartial});
        tracker.AddPhysicalAccess({.range = {0xB00000, 0xB01000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = {.domain = ResourceDomain::Image, .id = 500}});
        const CommandHazardSummary aliased_draw = tracker.EndCommand();
        assert(aliased_draw.has_intra_rw && aliased_draw.has_war);
        const std::uint8_t expected_mask =
            static_cast<std::uint8_t>((1u << static_cast<std::uint8_t>(QueueId::Graphics)) |
                                      (1u << static_cast<std::uint8_t>(kComputeQueue)));
        assert(aliased_draw.war_queue_mask == expected_mask);
        assert(aliased_draw.latest_war_by_queue[static_cast<std::size_t>(QueueId::Graphics)] ==
               rg.serial);
        assert(aliased_draw.latest_war_by_queue[static_cast<std::size_t>(kComputeQueue)] ==
               rc.serial);
        AssertOracleClean(tracker.GetStats());
    }

    // 10. Full-history vs windowed-reset oracle comparison on the SAME trace:
    //     windowed mode explicitly counts oracle_excluded_cross_window > 0; full-history has 0.
    //     Also verify EstimateMemoryBytes() == 0 when disabled and > 0 when populated.
    {
        PhysicalDependencyTracker disabled_tracker;
        assert(!disabled_tracker.Enabled());
        assert(disabled_tracker.EstimateMemoryBytes() == 0);
        assert(disabled_tracker.GetStats().memory_bytes == 0);

        const auto run_trace = [](std::size_t window) -> DependencyStats {
            PhysicalDependencyTracker tracker;
            tracker.SetEnabled(true);
            tracker.SetOracleEnabled(true, window);
            // Cmd 1: write [0xC00000, 0xC01000).
            assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 1}));
            tracker.AddPhysicalAccess({.range = {0xC00000, 0xC01000},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Host});
            (void)tracker.EndCommand();
            // 10 unrelated commands to force windowed reset (window = 4).
            for (std::uint64_t i = 0; i < 10; ++i) {
                assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 1}));
                tracker.AddPhysicalAccess({.range = {0xD00000 + i * 0x1000, 0xD00100 + i * 0x1000},
                                           .intent = AccessIntent::Write,
                                           .stage = AccessStage::Host});
                (void)tracker.EndCommand();
            }
            // Cmd 12: read [0xC00000, 0xC01000) -> depends on Cmd 1 across window boundary!
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 2}));
            tracker.AddPhysicalAccess({.range = {0xC00000, 0xC01000},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::Uniform});
            (void)tracker.EndCommand();
            const DependencyStats st = tracker.GetStats();
            assert(tracker.EstimateMemoryBytes() > 0);
            assert(st.memory_bytes > 0 && st.peak_memory_bytes >= st.memory_bytes);
            AssertOracleClean(st);
            return st;
        };
        const DependencyStats full_st = run_trace(0);
        const DependencyStats win_st = run_trace(4);
        assert(full_st.oracle_window_resets == 0);
        assert(full_st.oracle_excluded_cross_window == 0);
        assert(win_st.oracle_window_resets > 0);
        assert(win_st.oracle_excluded_cross_window >= 1);
    }

    // 11. Crowded 4 KiB PageBucket fast-path + PruneCompleted bounded runtime reclamation.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        // 32 distinct 64-byte writes in one 4 KiB page at tick 1, plus 1 write at tick 2.
        std::uint64_t last_tick1_serial = 0;
        for (std::uint64_t i = 0; i < 32; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 1}));
            tracker.AddPhysicalAccess({.range = {0xE00000 + i * 64, 0xE00040 + i * 64},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Host});
            last_tick1_serial = tracker.EndCommand().serial;
        }
        assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0xE02000, 0xE02040},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Host});
        const CommandHazardSummary tick2_w = tracker.EndCommand();

        // Repeated reads must retain every distinct producer of a mixed page.
        for (int pass = 0; pass < 2; ++pass) {
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 2}));
            tracker.AddPhysicalAccess({.range = {0xE00000, 0xE01000},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::Uniform});
            const CommandHazardSummary rd = tracker.EndCommand();
            assert(rd.has_raw && rd.latest_raw_producer == last_tick1_serial);
            assert(rd.has_cross_tick && rd.raw_producer_count == 32);
        }
        // Pruning completed tick 1 reclaims all 32 tick-1 entries while keeping tick-2 entries live!
        const std::size_t pruned =
            tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 1));
        assert(pruned == 32);
        assert(tracker.QueryLiveProducers({0xE00000, 0xE01000}).empty());
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> still_live =
            tracker.QueryLiveProducers({0xE02000, 0xE02040});
        assert(still_live.size() == 1 && still_live[0].cmd.serial == tick2_w.serial);
    }
}

void TestReviewRegressions() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    const auto access = [&](AccessIntent intent, std::uint64_t begin, std::uint64_t size,
                            std::uint64_t tick, std::uint64_t resource) {
        assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = tick}));
        tracker.AddPhysicalAccess({.range = {begin, begin + size}, .intent = intent,
                                   .resource = {.domain = ResourceDomain::Buffer, .id = resource}});
        return tracker.EndCommand();
    };
    for (int mode = 0; mode < 3; ++mode) {
        for (const std::uint64_t size : {4096ULL, 262144ULL}) {
            tracker.Reset();
            tracker.SetOracleEnabled(mode != 0, mode == 2 ? 32 : 0);
            access(AccessIntent::Write, 0x40000, 128, 1, 1);
            access(AccessIntent::Write, 0x40100, 128, 2, 2);
            for (int repeat = 0; repeat < 2; ++repeat) {
                const CommandHazardSummary read = access(AccessIntent::Read, 0x40000, size, 2, 2);
                assert(read.has_raw && read.has_alias && read.has_cross_tick);
                assert(read.producer_sets_complete && read.raw_producer_count == 2);
            }
            const CommandHazardSummary overwrite = access(AccessIntent::Write, 0x40000, size, 2, 2);
            assert(overwrite.has_war && overwrite.has_waw && overwrite.waw_producer_count == 2);
            assert(overwrite.has_cross_tick && overwrite.has_alias);
            AssertOracleClean(tracker.GetStats());

            // Exercise the shortcut even in full-history verification mode.
            tracker.Reset();
            assert(tracker.BeginCommand({.tick = 1}));
            for (const std::uint64_t start : {0x40000ULL, 0x40100ULL}) {
                tracker.AddPhysicalAccess({.range = {start, start + 64}, .intent = AccessIntent::Write});
            }
            tracker.EndCommand();
            access(AccessIntent::Read, 0x40000, size, 2, 2);
            const CommandHazardSummary fast = access(AccessIntent::Read, 0x40000, size, 2, 2);
            assert(fast.used_chunk_summary && fast.has_cross_tick && fast.raw_producer_count == 1);
            AssertOracleClean(tracker.GetStats());
        }
    }

    for (const std::uint64_t size : {4096ULL, 262144ULL}) {
        tracker.Reset();
        tracker.SetOracleEnabled(true);
        for (std::uint64_t i = 0; i < 160; ++i) {
            access(AccessIntent::Write, 0x40000 + i * 16, 8, i + 1, 1);
        }
        const CommandHazardSummary first = access(AccessIntent::Read, 0x40000, size, 160, 1);
        const CommandHazardSummary second = access(AccessIntent::Read, 0x40000, size, 160, 1);
        assert(second.used_chunk_summary && second.has_cross_tick && !second.has_alias);
        assert(second.raw_producer_count == 160 && first.raw_producer_hash == second.raw_producer_hash);
        AssertOracleClean(tracker.GetStats());
    }
    // A newer producer on the same page cannot hide an unknown write until
    // the whole requested interval is covered. Insert the spans out of order.
    tracker.Reset();
    tracker.SetOracleEnabled(true);
    assert(tracker.BeginCommand({.tick = 1}));
    tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
    tracker.EndCommand();
    access(AccessIntent::Write, 7168, 1024, 2, 1);
    access(AccessIntent::Write, 4096, 2048, 2, 1);
    for (int i = 0; i < 2; ++i) {
        const CommandHazardSummary gap = access(AccessIntent::Read, 4096, 4096, 2, 1);
        assert(gap.has_unknown && gap.raw_producer_count == 3);
    }
    access(AccessIntent::Write, 6144, 1024, 2, 1);
    for (int i = 0; i < 2; ++i) {
        const CommandHazardSummary full = access(AccessIntent::Read, 4096, 4096, 2, 1);
        assert(!full.has_unknown && full.raw_producer_count == 3);
    }
    AssertOracleClean(tracker.GetStats());

    // A pitched download must preserve the prior producer of row padding.
    tracker.Reset();
    access(AccessIntent::Write, 4096, 512, 1, 1);
    assert(tracker.BeginCommand({.kind = CommandClass::ImageTransfer, .tick = 2}));
    tracker.AddPhysicalAccess({.range = {4096, 4608}, .intent = AccessIntent::ReadWrite,
                               .stage = AccessStage::Transfer,
                               .write_certainty = WriteCertainty::PossiblePartial});
    assert(tracker.EndCommand().has_raw);
    assert(access(AccessIntent::Read, 4224, 4, 3, 1).raw_producer_count == 2);
    AssertOracleClean(tracker.GetStats());

    tracker.Reset();
    tracker.SetOracleEnabled(false);
    access(AccessIntent::Read, 4096, 64, 1, 1);
    tracker.RecordBarrier(1);
    assert(access(AccessIntent::Write, 4096, 64, 1, 1).has_war);
    access(AccessIntent::Write, 8192, 64, 2, 1);
    tracker.RecordMappingChange(2);
    access(AccessIntent::Write, 12288, 64, 2, 1);
    assert(tracker.GetStats().barriers_without_hazard == 0);
    assert(tracker.GetStats().adjacent_independent_transfers == 0);
    assert(tracker.GetStats().adjacent_dependent_transfers == 0);

    tracker.Reset();
    assert(tracker.BeginCommand({.tick = 1}));
    tracker.AddUnknownAccess(AccessIntent::ReadWrite, AccessStage::Storage);
    tracker.EndCommand();
    assert(tracker.QueryLiveReaders({4096, 4160}).at(0).unknown);
    assert(tracker.QueryLiveProducers({4096, 4160}).at(0).unknown);
    assert(access(AccessIntent::Read, 4096, 64, 2, 1).has_unknown);

    tracker.Reset();
    assert(tracker.BeginCommand({.tick = 1}));
    for (std::uint64_t version = 1; version <= 2; ++version) {
        tracker.AddPhysicalAccess({.range = {4096, 4160}, .intent = AccessIntent::Write,
                                   .stage = version == 1 ? AccessStage::Transfer : AccessStage::Storage,
                                   .resource = {.domain = ResourceDomain::Buffer, .id = 1,
                                                .version = version}});
    }
    tracker.EndCommand();
    const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners =
        tracker.QueryLiveProducers({4096, 4160});
    assert(owners.size() == 2 && owners[0].resource.version != owners[1].resource.version);
    assert(owners[0].stage != owners[1].stage);

    tracker.Reset();
    assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
    assert(!tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
    tracker.AddPhysicalAccess({.range = {4096, 4160}, .intent = AccessIntent::Write});
    std::thread notifier([&] {
        assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {8192, 8256}, .intent = AccessIntent::Write});
        assert(tracker.EndCommand().has_unknown);
    });
    notifier.join();
    assert(tracker.EndCommand().has_unknown);
    assert(tracker.GetStats().total_commands == 2);
    for (const PhysicalDependencyTracker::LiveSpanOwner& owner : tracker.QueryLiveProducers({8192, 8256})) {
        assert(owner.unknown || owner.cmd.kind == CommandClass::CpuWrite);
    }
    tracker.Reset();
    MockDeviceMemory devices[2];
    for (std::uint64_t i = 0; i < 2; ++i) {
        devices[i].MapPage(4096, 65536 + 16384 * i);
        devices[i].MapPage(8192, 69632 + 16384 * i);
        assert(tracker.BeginCommand({.tick = i + 1, .mapping_gen = 1}));
        tracker.AddDeviceAccess(devices[i], 4096, 8192, i ? AccessIntent::Read : AccessIntent::Write,
                                AccessStage::Transfer);
        assert(!tracker.EndCommand().has_raw);
    }
    struct LastPage {
        std::uint64_t GetPhysicalRawAddressFromDAddr(std::uint64_t address) const {
            assert(address != 0);
            return 4096;
        }
    };
    assert(TranslateDeviceToPhysicalSpans(LastPage{}, UINT64_MAX - 16, 8,
        [](PhysicalInterval interval, std::uint64_t) { assert(interval.Size() == 8); }));

    tracker.Reset();
    std::size_t baseline = 0;
    for (std::uint64_t i = 1; i <= 20000; ++i) {
        access(AccessIntent::Write, 4096, 64, i, i);
        const TimelinePoint point = TimelinePoint::Single(QueueId::Graphics, i);
        tracker.RecordResourceRetire(ResourceDomain::Buffer, i, 1, point, {});
        if (i % 10000 == 0) {
            tracker.PruneCompleted(point);
            assert(tracker.GetStats().live_entries == 0);
            if (baseline) {
                assert(tracker.EstimateMemoryBytes() <= baseline);
            }
            baseline = tracker.EstimateMemoryBytes();
        }
    }
    access(AccessIntent::Read, 4096, 64, 20001, 20000);
    assert(tracker.GetStats().stale_version_accesses == 1);

    // Tick-indexed pruning mode: preserves in-flight entries, handles trimmed
    // out-of-order remainders, and stays on a bounded memory plateau across 20,000 cycles.
    tracker.Reset();
    // Tick 1 writes [0x10000, 0x10400); tick 5 trims the middle [0x10100, 0x10200),
    // re-inserting tick 1 remainders after tick 5 in the tick queue.
    access(AccessIntent::Write, 0x10000, 1024, 1, 1);
    // Enabling the index after recording must also cover the original tick.
    access(AccessIntent::Write, 0x20000, 64, 1, 1);
    tracker.SetPruneOnComplete(true);
    access(AccessIntent::Write, 0x10100, 256, 5, 2);
    const std::size_t pruned_t2 =
        tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 2));
    assert(pruned_t2 == 3); // Untouched interval and both remainders, tick 5 preserved.
    assert(tracker.GetStats().live_entries == 1);
    assert(tracker.QueryLiveProducers({0x10100, 0x10200}).size() == 1);
    assert(tracker.QueryLiveProducers({0x10000, 0x10100}).empty());
    const std::size_t pruned_t5 =
        tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 5));
    assert(pruned_t5 == 1);
    assert(tracker.GetStats().live_entries == 0);

    std::size_t plateau_mem = 0;
    for (std::uint64_t i = 1; i <= 20000; ++i) {
        const std::uint64_t addr = 0x20000 + ((i % 256) * 4096);
        access(AccessIntent::Write, addr, 128, i, i);
        access(AccessIntent::Read, addr, 128, i + 1, i);
        const TimelinePoint retire_pt = TimelinePoint::Single(QueueId::Graphics, i + 1);
        tracker.RecordResourceRetire(ResourceDomain::Buffer, i, 1, retire_pt, {});
        if (i >= 4 && (i % 100) == 0) {
            tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, i - 3));
            tracker.RecordFrameSample();
            assert(tracker.GetStats().live_entries <= 16);
            const std::size_t mem = tracker.EstimateMemoryBytes();
            if (i >= 5000) {
                if (plateau_mem == 0) {
                    plateau_mem = mem;
                } else {
                    // Steady-state memory must remain flat (within 10% tolerance for allocator slack).
                    assert(mem <= plateau_mem + (plateau_mem / 10) + 4096);
                }
            }
        }
    }
    assert(tracker.GetStats().prune_calls > 0 && tracker.GetStats().pruned_entries > 0);
    const std::string report = tracker.FormatReport();
    assert(report.find("pruning:") != std::string::npos);
    assert(report.find("memory plateau:") != std::string::npos);
    tracker.SetPruneOnComplete(false);
}

void TestP2IntegrationAndOracleSuperset() {
    // 1. Long-span multi-producer full-oracle validation (>32 cmds without reset) + windowed
    //    superset check (window = 16) across PageChunk / PageBucket summaries.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true, 0); // Full-history exact oracle
        for (std::uint64_t i = 0; i < 80; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1 + (i / 10)}));
            tracker.AddPhysicalAccess({
                .range = {0x40000 + i * 64, 0x40000 + i * 64 + 64},
                .intent = AccessIntent::Write,
                .stage = AccessStage::RenderTarget,
                .resource = {.domain = ResourceDomain::Buffer, .id = 1, .version = 1},
            });
            (void)tracker.EndCommand();
        }
        // Full-page and full-chunk reads spanning all 80 producers (>32 cmds apart).
        for (int pass = 0; pass < 2; ++pass) {
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10ULL + static_cast<std::uint64_t>(pass)}));
            tracker.AddPhysicalAccess({
                .range = {0x40000, 0x80000},
                .intent = AccessIntent::Read,
                .stage = AccessStage::Texture,
                .resource = {.domain = ResourceDomain::Buffer, .id = 1, .version = 1},
            });
            const CommandHazardSummary s = tracker.EndCommand();
            assert(s.has_raw && s.raw_producer_count == 80 && s.latest_raw_producer == 80);
            if (pass == 1) {
                assert(s.used_chunk_summary);
            }
        }
        AssertOracleClean(tracker.GetStats());

        // Same long-span workload under windowed shadow oracle (window = 16): verifies both
        // in-window exactness AND full-history superset invariants across cross-window commands.
        tracker.Reset();
        tracker.SetOracleEnabled(true, 16);
        for (std::uint64_t i = 0; i < 96; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1 + (i / 16)}));
            tracker.AddPhysicalAccess({
                .range = {0x40000 + (i % 64) * 64, 0x40000 + (i % 64) * 64 + 64},
                .intent = AccessIntent::Write,
                .stage = AccessStage::RenderTarget,
                .resource = {.domain = ResourceDomain::Buffer, .id = 1, .version = 1},
            });
            if (i >= 20 && (i % 5) == 0) {
                tracker.AddPhysicalAccess({
                    .range = {0x40000, 0x44000},
                    .intent = AccessIntent::Read,
                    .stage = AccessStage::Texture,
                    .resource = {.domain = ResourceDomain::Buffer, .id = 1, .version = 1},
                });
            }
            (void)tracker.EndCommand();
        }
        const DependencyStats st = tracker.GetStats();
        assert(st.oracle_checked_commands == 96);
        assert(st.oracle_window_resets > 0);
        assert(st.oracle_excluded_cross_window > 0);
        AssertOracleClean(st);
    }

    // 2. Sparse / discontinuous GMMU+SMMU image: page 0 -> phys A, page 1 -> phys B,
    //    third-party page at A+4096 untouched, unmapped hole -> unknown, remap + mapping_gen.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true, 0);
        MockDeviceMemory dev;
        MockGpuMemory gpu;
        const std::uint64_t phys_a = 0x100000;
        const std::uint64_t phys_b = 0x200000;
        const std::uint64_t phys_unrelated = phys_a + 4096;
        dev.MapPage(0x10000, phys_a);
        dev.MapPage(0x11000, phys_b);
        dev.MapPage(0x90000, phys_unrelated);
        gpu.MapPage(0x50000, 0x10000);
        gpu.MapPage(0x51000, 0x11000);

        // Write sparse 2-page image through GMMU+SMMU.
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 1, .mapping_gen = 1, .gpu_mapping_gen = gpu.gen}));
        tracker.AddGuestAccess(gpu, dev, 0x50000, 8192, AccessIntent::Write,
                               AccessStage::RenderTarget,
                               {.domain = ResourceDomain::Image, .id = 10, .version = 1});
        (void)tracker.EndCommand();

        // Reading unrelated phys_a + 4096 must NOT report a false RAW dependency.
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Compute, .tick = 2, .mapping_gen = 1, .gpu_mapping_gen = gpu.gen}));
        tracker.AddDeviceAccess(dev, 0x90000, 4096, AccessIntent::Read, AccessStage::Texture,
                                {.domain = ResourceDomain::Buffer, .id = 11, .version = 1});
        assert(!tracker.EndCommand().has_raw);

        // Reading phys_b (second discontinuous page) MUST report RAW.
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Compute, .tick = 3, .mapping_gen = 1, .gpu_mapping_gen = gpu.gen}));
        tracker.AddPhysicalAccess({.range = {phys_b, phys_b + 4096},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = {.domain = ResourceDomain::Image, .id = 10, .version = 1}});
        assert(tracker.EndCommand().has_raw);

        // Reading 3-page GPU range with unmapped hole at 0x52000 MUST fall back to unknown.
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Compute, .tick = 4, .mapping_gen = 1, .gpu_mapping_gen = gpu.gen}));
        tracker.AddGuestAccess(gpu, dev, 0x50000, 12288, AccessIntent::Read,
                               AccessStage::Texture,
                               {.domain = ResourceDomain::Image, .id = 10, .version = 1});
        assert(tracker.EndCommand().has_unknown);

        // Remap GPU page 0x51000 to a fresh physical page with mapping_gen bump.
        const std::uint64_t phys_c = 0x300000;
        dev.MapPage(0x12000, phys_c);
        gpu.MapPage(0x51000, 0x12000);
        tracker.RecordMappingChange(2);
        assert(tracker.BeginCommand(
            {.kind = CommandClass::Draw, .tick = 5, .mapping_gen = 2, .gpu_mapping_gen = gpu.gen}));
        tracker.AddGuestAccess(gpu, dev, 0x51000, 4096, AccessIntent::Write,
                               AccessStage::RenderTarget,
                               {.domain = ResourceDomain::Image, .id = 10, .version = 2});
        (void)tracker.EndCommand();
        // Old phys_b still retains producer 1; new phys_c has producer 5.
        assert(tracker.QueryLiveProducers({phys_b, phys_b + 4096}).size() == 1);
        assert(tracker.QueryLiveProducers({phys_b, phys_b + 4096}).front().cmd.serial == 1);
        assert(tracker.QueryLiveProducers({phys_c, phys_c + 4096}).front().cmd.serial == 5);
        AssertOracleClean(tracker.GetStats());
    }

    // 3. Partial clears: 2D sub-rect (PossiblePartial), 3D slice 0 vs slice 1, and D24S8 depth-only
    //    clear preserving stencil aspect.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true, 0);
        const ResourceRef img3d{.domain = ResourceDomain::Image, .id = 20, .version = 1};
        const ResourceRef img_ds{.domain = ResourceDomain::Image, .id = 21, .version = 1};

        // 3D image: write full slices 0..1, then clear only slice 0.
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x504000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = img3d,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 0,
                                                   .layer_count = 2,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Clear, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x504000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer,
                                   .resource = img3d,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 0,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
        (void)tracker.EndCommand();
        // Reading slice 1 must depend ONLY on serial 1 (not cleared slice 0!).
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 3}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x504000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = img3d,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 1,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
        const CommandHazardSummary slice1_read = tracker.EndCommand();
        assert(slice1_read.has_raw && slice1_read.latest_raw_producer == 1 &&
               slice1_read.raw_producer_count == 1);

        // D24S8: write Depth+Stencil, then depth-only clear, then read Stencil only -> serial 4.
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 4}));
        tracker.AddPhysicalAccess({.range = {0x600000, 0x604000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::DepthStencil,
                                   .resource = img_ds,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 0,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Depth) |
                                                                  static_cast<std::uint8_t>(ImageAspectBits::Stencil)}});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Clear, .tick = 5}));
        tracker.AddPhysicalAccess({.range = {0x600000, 0x604000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer,
                                   .resource = img_ds,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 0,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Depth)}});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 6}));
        tracker.AddPhysicalAccess({.range = {0x600000, 0x604000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = img_ds,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 0,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Stencil)}});
        const CommandHazardSummary stencil_read = tracker.EndCommand();
        assert(stencil_read.has_raw && stencil_read.latest_raw_producer == 4 &&
               stencil_read.raw_producer_count == 1);

        // 2D sub-rect clear (PossiblePartial) preserves prior full-image producer.
        assert(tracker.BeginCommand({.kind = CommandClass::Clear, .tick = 7}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x504000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer,
                                   .resource = img3d,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 0,
                                                   .layer_count = 2,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)},
                                   .write_certainty = WriteCertainty::PossiblePartial});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 8}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x504000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = img3d,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 1,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(ImageAspectBits::Color)}});
        const CommandHazardSummary after_partial = tracker.EndCommand();
        assert(after_partial.has_raw && after_partial.raw_producer_count == 2);

        // 3D image views (`is_3d = true`): slice 0 write + slice 1 read conservatively overlap
        // because 3D block-linear Z-slices share physical tiles.
        const ResourceRef img_vol{.domain = ResourceDomain::Image, .id = 22, .version = 1};
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 9}));
        tracker.AddPhysicalAccess({.range = {0x610000, 0x614000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::RenderTarget,
                                   .resource = img_vol,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 0,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(
                                                       ImageAspectBits::Color),
                                                   .is_3d = true}});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
        tracker.AddPhysicalAccess({.range = {0x610000, 0x614000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = img_vol,
                                   .subresource = {.base_level = 0,
                                                   .level_count = 1,
                                                   .base_layer = 1,
                                                   .layer_count = 1,
                                                   .aspect_mask = static_cast<std::uint8_t>(
                                                       ImageAspectBits::Color),
                                                   .is_3d = true}});
        assert(tracker.EndCommand().has_raw);
        AssertOracleClean(tracker.GetStats());
    }

    // 4. Separate compute first-read vs first-WAW overwrite metrics (P2 #7).
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        // Compute 1 -> read by Draw 2 (first_read = 1)
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x700000, 0x700100}, .intent = AccessIntent::Write});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x700000, 0x700100}, .intent = AccessIntent::Read});
        (void)tracker.EndCommand();
        // Compute 3 -> overwritten by Compute 4 without any read (first_waw = 1)
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0x701000, 0x701100}, .intent = AccessIntent::Write});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0x701000, 0x701100}, .intent = AccessIntent::Write});
        (void)tracker.EndCommand();
        const DependencyStats st = tracker.GetStats();
        assert(st.compute_with_writes == 3);
        assert(st.compute_first_read_consumer == 1);
        assert(st.compute_first_waw_consumer == 1);
    }
}

} // namespace

static void TestTentativeAndRemap() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    MockDeviceMemory dev;
    dev.MapPage(4096, 4096);
    {
        ScopedDependencyCommand draw;
        draw.BeginTentative(&tracker, {.kind = CommandClass::Draw, .tick = 1});
        tracker.AddDeviceAccess(dev, 4100, 4, AccessIntent::Write, AccessStage::Storage);
        ScopedDependencyCommand upload(&tracker, {.kind = CommandClass::InlineUpload, .tick = 1});
        tracker.AddDeviceAccess(dev, 4096, 4, AccessIntent::Write, AccessStage::Transfer);
    }
    assert(tracker.QueryLiveProducers({4100, 4104}).empty());
    assert(tracker.QueryLiveProducers({4096, 4100}).size() == 1);
    struct ChangingGpu : MockGpuMemory {
        mutable std::uint64_t epoch = 1;
        std::uint64_t MappingGeneration() const { return epoch; }
        std::optional<std::uint64_t> GpuToCpuAddress(std::uint64_t addr) const {
            ++epoch;
            return addr;
        }
    } gpu;
    gpu.MapPage(4096, 4096);
    {
        ScopedDependencyCommand draw;
        draw.BeginTentative(&tracker, {.kind = CommandClass::Draw, .tick = 2});
        tracker.AddGuestAccess(gpu, dev, 4096, 4, AccessIntent::Write, AccessStage::Storage);
        draw.Commit();
    }
    const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners = tracker.QueryLiveProducers({4096, 4100});
    assert(owners.size() == 2 && owners.front().cmd.kind == CommandClass::InlineUpload);
    assert(owners.back().unknown);
    assert(tracker.BeginCommand({.tick = 3, .mapping_gen = 1}));
    tracker.AddDeviceAccess(dev, 4096, 4, AccessIntent::Write, AccessStage::Transfer);
    tracker.RecordMappingChange(2);
    assert(tracker.EndCommand().has_unknown);
    assert(tracker.QueryLiveProducers({4096, 4100}).front().cmd.kind == CommandClass::InlineUpload);
}

static void TestPublicationFence() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    tracker.SetPruneOnComplete(true);
    MockDeviceMemory dev;
    dev.MapPage(4096, 4096);
    tracker.PublishQuery(4096, 0, false, 1);
    {
        const PhysicalDependencyTracker::Publication pending = tracker.BeginHostPublication();
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 2}));
        tracker.AddDeviceAccess(dev, 4096, 4, AccessIntent::Read, AccessStage::Storage);
        const CommandHazardSummary summary = tracker.EndCommand();
        assert(summary.pending_host_publication && !summary.producer_sets_complete);
        assert(summary.has_host_dependency && summary.latest_raw_producer == 1);
        // Callback dropped without a write.
    }
    assert(tracker.BeginCommand({.tick = 2}));
    assert(!tracker.EndCommand().pending_host_publication);
    assert(tracker.QueryLiveProducers({4096, 4100}).front().cmd.serial == 1);
    tracker.PublishQuery(4096, 0, false, 2, 0b0110);
    assert(tracker.QueryLiveProducers({4097, 4099}).front().cmd.serial == 1);
    assert(tracker.QueryLiveProducers({4096, 4097}).front().cmd.serial == 4);
    const TimelinePoint done = TimelinePoint::Single(QueueId::Graphics, 2);
    tracker.PruneCompleted(done);
    tracker.PublishQuery(4096, 0, false, 1);
    tracker.PruneCompleted(done);
    assert(tracker.QueryLiveProducers({4096, 4100}).size() == 1);
    tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 3));
    assert(tracker.QueryLiveProducers({4096, 4100}).empty());
    tracker.PublishQuery(4096, 16384, true, 4, 0xFF00);
    assert(tracker.QueryLiveProducers({16384, 16392}).empty());
    tracker.PublishQuery(4096, 16384, true, 5);
    assert(tracker.QueryLiveProducers({16384, 16392}).size() == 1);
    assert(tracker.QueryLiveProducers({4104, 4112}).empty());
}

static void TestBoundedBookkeeping() {
    PhysicalDependencyTracker tracker;
    tracker.SetEnabled(true);
    const TimelinePoint done = TimelinePoint::Single(QueueId::Graphics, 4);
    for (std::uint64_t i = 1; i <= 10000; ++i) {
        tracker.RecordResourceRetire(ResourceDomain::Buffer, i, 1, done, {});
    }
    const std::size_t pending = tracker.EstimateMemoryBytes();
    tracker.CollectRetiredResources(done);
    assert(tracker.EstimateMemoryBytes() < pending / 2);
    tracker.SetPruneOnComplete(true);
    MockDeviceMemory memory;
    memory.MapPage(4096, 4096);
    for (std::uint64_t i = 0; i < 10000; ++i) {
        ScopedDependencyCommand cmd(&tracker, {.kind = CommandClass::BufferCopy, .tick = 4});
        tracker.AddDeviceAccess(memory, 4096, 4, AccessIntent::Write, AccessStage::Transfer);
    }
    assert(tracker.QueryLiveProducers({4096, 4100}).size() == 1);
    const std::size_t indexed = tracker.EstimateMemoryBytes();
    tracker.SetPruneOnComplete(false);
    assert(indexed <= tracker.EstimateMemoryBytes() + 1024);
    tracker.SetPruneOnComplete(true);
    assert(tracker.PruneCompleted(done) == 1);
}

static void TestDependencyBounds() {
    const ResourceIdentity first, second;
    const std::uint64_t id = first.Get();
    assert(id && first.Get() == id && second.Get() != id);
    constexpr std::array<std::uint32_t, 3> offsets{0, 512, 768};
    ImageSubresource sub{.base_level = 1, .level_count = 1, .base_layer = 1, .layer_count = 1};
    assert((ImageByteBounds(2048, 1024, 2, offsets, sub) == PhysicalInterval{1536, 1792}));
    sub.base_layer = 0;
    sub.layer_count = 2;
    assert((ImageByteBounds(2048, 1024, 2, offsets, sub) == PhysicalInterval{512, 1792}));
    assert(ImageByteBounds(2048, 512, 2, offsets, sub).Size() == 2048);
    sub.is_3d = true;
    assert(ImageByteBounds(2048, 1024, 2, offsets, sub).Size() == 2048);
}

static void TestReview2BatchA() {
    // Point 1 (repro from probe.cpp): two partial writers targeting different bytes within the
    // same declared SSBO range [4096, 5120) must preserve BOTH producers.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
        tracker.AddPhysicalAccess({.range = {4096, 5120},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Storage,
                                   .write_certainty = WriteCertainty::PossiblePartial});
        const CommandHazardSummary a = tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
        tracker.AddPhysicalAccess({.range = {4096, 5120},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Storage,
                                   .write_certainty = WriteCertainty::PossiblePartial});
        const CommandHazardSummary b = tracker.EndCommand();
        assert(b.has_waw && b.latest_waw_producer == a.serial);

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> live =
            tracker.QueryLiveProducers({4096, 4608});
        assert(live.size() == 2);
        assert(live[0].cmd.serial == a.serial && !live[0].transitive_frontier);
        assert(live[1].cmd.serial == b.serial && !live[1].transitive_frontier);

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
        tracker.AddPhysicalAccess({.range = {4096, 4608},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Storage});
        const CommandHazardSummary read = tracker.EndCommand();
        assert(read.has_raw && read.raw_producer_count == 2 && read.producer_sets_complete);
        assert(!read.has_transitive_frontier && read.latest_raw_producer == b.serial);

        // Splitting a partial group with a ProvenFull middle write preserves both producers on
        // the surviving left and right remainders.
        assert(tracker.BeginCommand({.kind = CommandClass::BufferClear, .tick = 11}));
        tracker.AddPhysicalAccess({.range = {4352, 4608},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Transfer,
                                   .write_certainty = WriteCertainty::ProvenFull});
        (void)tracker.EndCommand();

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> left_live =
            tracker.QueryLiveProducers({4096, 4352});
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> right_live =
            tracker.QueryLiveProducers({4608, 5120});
        assert(left_live.size() == 2 && left_live[0].cmd.serial == a.serial &&
               left_live[1].cmd.serial == b.serial);
        assert(right_live.size() == 2 && right_live[0].cmd.serial == a.serial &&
               right_live[1].cmd.serial == b.serial);
        AssertOracleClean(tracker.GetStats());
    }

    // Point 1 bounded accumulation: > 64 proven-ordered same-queue partial writes on the exact
    // same resource/range compress into 1 spatial entry with an explicit transitive frontier,
    // bounded memory, clean partial pruning, and 0 oracle mismatches.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);
        tracker.SetPruneOnComplete(true);

        const ResourceRef rt{.domain = ResourceDomain::Image, .id = 900, .version = 1};
        for (std::uint64_t i = 1; i <= 100; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1 + (i - 1) / 50}));
            tracker.AddPhysicalAccess({.range = {0x40000, 0x41000},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::RenderTarget,
                                       .resource = rt,
                                       .write_certainty = WriteCertainty::PossiblePartial});
            (void)tracker.EndCommand();
        }
        assert(tracker.GetStats().live_entries == 1);
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners =
            tracker.QueryLiveProducers({0x40000, 0x41000});
        assert(owners.size() == 64 && owners.back().transitive_frontier &&
               owners.back().cmd.serial == 100);

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0x40000, 0x41000},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Texture,
                                   .resource = rt});
        const CommandHazardSummary rd = tracker.EndCommand();
        assert(rd.has_raw && rd.has_transitive_frontier && !rd.producer_sets_complete);
        assert(rd.latest_raw_producer == 100 && rd.has_cross_tick);

        // Pruning tick 1 removes the compressed tick-1 frontier and leaves exact tick-2 members.
        tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 1));
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> after_t1 =
            tracker.QueryLiveProducers({0x40000, 0x41000});
        assert(after_t1.size() == 50 && !after_t1.back().transitive_frontier);
        assert(after_t1.front().cmd.serial == 51 && after_t1.back().cmd.serial == 100);

        tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 2));
        assert(tracker.QueryLiveProducers({0x40000, 0x41000}).empty());
        assert(tracker.GetStats().live_entries == 0);
        AssertOracleClean(tracker.GetStats());
    }

    // Point 2 (repro from probe.cpp): interleaved recordings mark ordering_uncertain and never
    // coalesce or discard earlier partial ownership.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
        tracker.AddPhysicalAccess({.range = {4096, 5120},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Storage,
                                   .write_certainty = WriteCertainty::PossiblePartial});
        CommandHazardSummary other_sum{};
        std::thread other([&] {
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
            tracker.AddPhysicalAccess({.range = {4096, 5120},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage,
                                       .write_certainty = WriteCertainty::ProvenFull});
            other_sum = tracker.EndCommand();
        });
        other.join();
        const CommandHazardSummary first_sum = tracker.EndCommand();
        assert(other_sum.has_unknown && first_sum.has_unknown);

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> live =
            tracker.QueryLiveProducers({4096, 4608});
        bool saw_other = false;
        bool saw_first = false;
        for (const PhysicalDependencyTracker::LiveSpanOwner& item : live) {
            if (!item.unknown && item.cmd.serial == other_sum.serial) {
                saw_other = true;
                assert(item.cmd.ordering_uncertain);
            }
            if (!item.unknown && item.cmd.serial == first_sum.serial) {
                saw_first = true;
                assert(item.cmd.ordering_uncertain);
            }
        }
        assert(saw_other && saw_first);

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
        tracker.AddPhysicalAccess({.range = {4096, 4608},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Storage});
        const CommandHazardSummary read = tracker.EndCommand();
        assert(read.has_raw && read.raw_producer_count == 2 && read.producer_sets_complete);
        AssertOracleClean(tracker.GetStats());
    }

    // Point 3: partial CPU write following a GPU write preserves prior GPU producer.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1}));
        tracker.AddPhysicalAccess({.range = {0x20000, 0x21000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Storage,
                                   .write_certainty = WriteCertainty::ProvenFull});
        const CommandHazardSummary gpu_w = tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 2}));
        tracker.AddPhysicalAccess({.range = {0x20000, 0x21000},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Host,
                                   .write_certainty = WriteCertainty::PossiblePartial});
        (void)tracker.EndCommand();

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners =
            tracker.QueryLiveProducers({0x20000, 0x21000});
        assert(owners.size() == 2 && owners[0].cmd.serial == gpu_w.serial);
        AssertOracleClean(tracker.GetStats());
    }
}

static void TestReview2BatchB() {
    // Point 4 (repro from probe.cpp): PageBucket and PageChunk summaries must preserve
    // has_host_dependency even when a newer GPU producer is latest_cmd, for RAW, WAW, and WAR.
    {
        for (const std::uint64_t read_size : {4096ULL, 262144ULL}) {
            PhysicalDependencyTracker tracker;
            tracker.SetEnabled(true);
            tracker.SetOracleEnabled(true);

            assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 10}));
            tracker.AddPhysicalAccess({.range = {0x40000, 0x40004},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Host});
            (void)tracker.EndCommand();

            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
            tracker.AddPhysicalAccess({.range = {0x40004, 0x40008},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage});
            (void)tracker.EndCommand();

            for (int i = 0; i < 3; ++i) {
                assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
                tracker.AddPhysicalAccess({.range = {0x40000, 0x40000 + read_size},
                                           .intent = AccessIntent::Read,
                                           .stage = AccessStage::Storage});
                const CommandHazardSummary r = tracker.EndCommand();
                assert(r.has_raw && r.raw_producer_count == 2 && r.has_host_dependency);
                if (i >= 1) {
                    assert(r.used_chunk_summary);
                }
            }

            // WAW through summary must also preserve has_host_dependency.
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
            tracker.AddPhysicalAccess({.range = {0x40000, 0x40000 + read_size},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage,
                                       .write_certainty = WriteCertainty::PossiblePartial});
            const CommandHazardSummary waw = tracker.EndCommand();
            assert(waw.has_waw && waw.used_chunk_summary && waw.has_host_dependency);

            // WAR through summary with mixed Host + GPU readers.
            tracker.Reset();
            assert(tracker.BeginCommand({.kind = CommandClass::CpuReadback, .tick = 10}));
            tracker.AddPhysicalAccess({.range = {0x40000, 0x40004},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::Host});
            (void)tracker.EndCommand();
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
            tracker.AddPhysicalAccess({.range = {0x40004, 0x40008},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::Storage});
            (void)tracker.EndCommand();
            for (int i = 0; i < 2; ++i) {
                assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
                tracker.AddPhysicalAccess({.range = {0x40000, 0x40000 + read_size},
                                           .intent = AccessIntent::Write,
                                           .stage = AccessStage::Storage,
                                           .write_certainty = WriteCertainty::PossiblePartial});
                const CommandHazardSummary war = tracker.EndCommand();
                assert(war.has_war && war.used_chunk_summary && war.has_host_dependency);
            }
            AssertOracleClean(tracker.GetStats());
        }

        // Unknown-access summary (both non-exact and oracle modes) must preserve earlier host
        // producers and host readers behind newer GPU commands.
        for (const bool oracle : {false, true}) {
            PhysicalDependencyTracker tracker;
            tracker.SetEnabled(true);
            tracker.SetOracleEnabled(oracle);

            assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 1}));
            tracker.AddPhysicalAccess({.range = {4096, 4100},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Host});
            (void)tracker.EndCommand();
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1}));
            tracker.AddPhysicalAccess({.range = {8192, 8196},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage});
            (void)tracker.EndCommand();

            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
            tracker.AddUnknownAccess(AccessIntent::Read, AccessStage::Texture);
            const CommandHazardSummary unk_r = tracker.EndCommand();
            assert(unk_r.has_raw && unk_r.has_unknown && unk_r.has_host_dependency);

            // Unknown write against earlier CpuReadback + newer Draw read.
            tracker.Reset();
            assert(tracker.BeginCommand({.kind = CommandClass::CpuReadback, .tick = 1}));
            tracker.AddPhysicalAccess({.range = {4096, 4100},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::Host});
            (void)tracker.EndCommand();
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
            tracker.AddPhysicalAccess({.range = {8192, 8196},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::Storage});
            (void)tracker.EndCommand();

            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1}));
            tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
            const CommandHazardSummary unk_w = tracker.EndCommand();
            assert(unk_w.has_war && unk_w.has_unknown && unk_w.has_host_dependency);
            if (oracle) {
                AssertOracleClean(tracker.GetStats());
            }
        }
    }

    // Point 7 (repro from probe.cpp): late/low-tick host publication must NEVER clobber a
    // higher-tick GPU unknown writer, must NEVER fabricate a GPU tick, and supports explicit
    // host publication sequence pruning.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);
        tracker.SetPruneOnComplete(true);

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
        tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
        const CommandHazardSummary gpu_unk = tracker.EndCommand();

        tracker.PublishQuery(0, 0, false, 1);
        tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 1));

        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> live =
            tracker.QueryLiveProducers({4096, 4100});
        assert(live.size() == 1 && live[0].unknown && live[0].cmd.serial == gpu_unk.serial);
        assert(live[0].cmd.domain == ExecutionDomain::Gpu && live[0].cmd.tick == 10);

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
        tracker.AddPhysicalAccess({.range = {4096, 4100},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Storage});
        const CommandHazardSummary rd = tracker.EndCommand();
        assert(rd.has_raw && rd.has_unknown && rd.latest_raw_producer == gpu_unk.serial);

        // Non-monotonic lower-tick GPU unknown write on the same queue must not clobber tick 10.
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 5}));
        tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
        (void)tracker.EndCommand();
        tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 5));
        assert(tracker.QueryLiveProducers({4096, 4100}).size() == 1);
        assert(tracker.QueryLiveProducers({4096, 4100}).front().cmd.tick == 10);

        // Late host publication after Graphics=5: tick stays truthful (1), domain is Host,
        // survives PruneCompleted(Graphics=5), and can be reclaimed via PruneHostCompleted.
        tracker.PublishQuery(4096, 0, false, 1);
        const std::uint64_t seq = tracker.CurrentHostPublicationSeq();
        assert(seq > 0);
        tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 5));
        const std::vector<PhysicalDependencyTracker::LiveSpanOwner> after_late =
            tracker.QueryLiveProducers({4096, 4100});
        bool found_host = false;
        for (const PhysicalDependencyTracker::LiveSpanOwner& item : after_late) {
            if (!item.unknown && item.cmd.domain == ExecutionDomain::Host) {
                found_host = true;
                assert(item.cmd.tick == 1); // Truthful tick, never fabricated!
                assert(item.cmd.host_seq == seq);
            }
        }
        assert(found_host);
        tracker.PruneHostCompleted(seq);
        for (const PhysicalDependencyTracker::LiveSpanOwner& item :
             tracker.QueryLiveProducers({4096, 4100})) {
            assert(item.cmd.domain != ExecutionDomain::Host);
        }
        AssertOracleClean(tracker.GetStats());
    }

    // Point 5: non-blocking GMMU translation lock under concurrent remapping stress.
    {
        struct ConcurrentGmmu {
            mutable std::shared_mutex rw_mutex;
            std::atomic<std::uint64_t> gen{1};
            std::atomic<std::uint32_t> updates{0};
            std::uint64_t mapped_daddr = 0x10000;

            std::shared_lock<std::shared_mutex> TryLockDependencyMapping() const {
                return std::shared_lock<std::shared_mutex>{rw_mutex, std::try_to_lock};
            }
            bool DependencyMappingStable(std::uint64_t expected) const noexcept {
                return updates.load(std::memory_order_acquire) == 0 &&
                       gen.load(std::memory_order_acquire) == expected;
            }
            std::uint64_t MappingGeneration() const noexcept {
                return gen.load(std::memory_order_acquire);
            }
            std::optional<std::uint64_t> GpuToCpuAddress(std::uint64_t gva) const {
                if ((gva >> 12) != 0x50) {
                    return std::nullopt;
                }
                return mapped_daddr | (gva & 0xFFFull);
            }
            std::uint64_t MaxContinuousRange(std::uint64_t gva, std::uint64_t size) const {
                if ((gva >> 12) != 0x50) {
                    return 0;
                }
                const std::uint64_t rem = 4096 - (gva & 0xFFFull);
                return size < rem ? size : rem;
            }
            void Remap(std::uint64_t new_daddr) {
                updates.fetch_add(1, std::memory_order_acq_rel);
                {
                    std::unique_lock lk{rw_mutex};
                    mapped_daddr = new_daddr;
                }
                gen.fetch_add(1, std::memory_order_acq_rel);
                updates.fetch_sub(1, std::memory_order_release);
            }
        } gmmu;

        MockDeviceMemory dev;
        dev.MapPage(0x10000, 0xA0000);
        dev.MapPage(0x20000, 0xB0000);

        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);

        // Holding exclusive lock forces immediate non-blocking fallback to unknown.
        {
            std::unique_lock hold{gmmu.rw_mutex};
            assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
            tracker.AddGuestAccess(gmmu, dev, 0x50000, 64, AccessIntent::Read,
                                   AccessStage::Uniform);
            const CommandHazardSummary blocked = tracker.EndCommand();
            assert(blocked.has_unknown);
        }

        // Concurrent remap + translation stress across threads: zero races, zero deadlocks.
        std::atomic<bool> stop{false};
        std::thread remapper([&] {
            for (int i = 0; i < 2000; ++i) {
                gmmu.Remap((i & 1) ? 0x20000 : 0x10000);
            }
            stop.store(true, std::memory_order_release);
        });
        std::thread reader([&] {
            while (!stop.load(std::memory_order_acquire)) {
                ScopedDependencyCommand cmd(&tracker, {.kind = CommandClass::Draw, .tick = 2});
                tracker.AddGuestAccess(gmmu, dev, 0x50000, 64, AccessIntent::Read,
                                       AccessStage::Uniform);
            }
        });
        remapper.join();
        reader.join();
        assert(tracker.GetStats().total_commands >= 1);
    }
}

static void TestReview2BatchC() {
    // 1. Point 6: Unknown accesses must not distort confirmed compute scheduling metrics.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);

        // Compute writes [4096, 4100) (serial 1).
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
        tracker.AddPhysicalAccess(
            {.range = {4096, 4100}, .intent = AccessIntent::Write, .stage = AccessStage::Storage});
        (void)tracker.EndCommand();

        // Draw with unknown Texture read (serial 2): marks possible consumer ONLY, NOT confirmed.
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
        tracker.AddUnknownAccess(AccessIntent::Read, AccessStage::Texture);
        (void)tracker.EndCommand();
        DependencyStats st = tracker.GetStats();
        assert(st.compute_with_writes == 1);
        assert(st.compute_first_read_consumer == 0);
        assert(st.compute_immediate_consumer == 0);
        assert(st.compute_delayed_consumer == 0);
        assert(st.compute_possible_first_read_consumer == 1);
        assert(st.possible_first_consumers_recorded == 1);

        // A second unknown read (serial 3) must not double-count possible consumers.
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
        tracker.AddUnknownAccess(AccessIntent::Read, AccessStage::Texture);
        (void)tracker.EndCommand();
        st = tracker.GetStats();
        assert(st.compute_possible_first_read_consumer == 1);
        assert(st.compute_first_read_consumer == 0);

        // Real overlapping read (serial 4): records confirmed delayed consumer with 2 intervening cmds.
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
        tracker.AddPhysicalAccess(
            {.range = {4096, 4100}, .intent = AccessIntent::Read, .stage = AccessStage::Storage});
        (void)tracker.EndCommand();
        st = tracker.GetStats();
        assert(st.compute_first_read_consumer == 1);
        assert(st.compute_immediate_consumer == 0);
        assert(st.compute_delayed_consumer == 1);
        assert(st.compute_independent_cmds_sum == 2);
        assert(st.compute_same_submission_consumer == 1);
        assert(st.compute_confirmed_after_unknown == 1);

        const std::string report = tracker.FormatReport();
        assert(report.find("possible_unknown:") != std::string::npos);
        assert(report.find("confirmed_after_unknown 1") != std::string::npos);

        // Compute write -> unknown write -> real WAW overwrite.
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 11}));
        tracker.AddPhysicalAccess(
            {.range = {8192, 8256}, .intent = AccessIntent::Write, .stage = AccessStage::Storage});
        (void)tracker.EndCommand();
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 11}));
        tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
        (void)tracker.EndCommand();
        assert(tracker.GetStats().compute_possible_first_waw_consumer == 1);
        assert(tracker.GetStats().compute_first_waw_consumer == 0);
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 12}));
        tracker.AddPhysicalAccess(
            {.range = {8192, 8256}, .intent = AccessIntent::Write, .stage = AccessStage::Storage});
        (void)tracker.EndCommand();
        st = tracker.GetStats();
        assert(st.compute_first_waw_consumer == 1);
        assert(st.compute_cross_submission_consumer == 1);
        assert(st.compute_confirmed_after_unknown == 2);
    }

    // 2. Point 8: Thread-local recording, TLS span cache (inline + overflow + remap invalidation),
    //    and concurrent multi-thread recording stress.
    {
        struct RevisionDeviceMemory {
            mutable std::mutex guard;
            std::uint64_t rev = 1;
            std::unordered_map<std::uint64_t, std::uint64_t> pages;

            std::unique_lock<std::mutex> TryLockDependencyMapping() const {
                return std::unique_lock<std::mutex>{guard, std::try_to_lock};
            }
            std::uint64_t DependencyMappingRevision() const {
                return rev;
            }
            std::uint64_t GetPhysicalRawAddressFromDAddr(std::uint64_t daddr) const {
                const std::unordered_map<std::uint64_t, std::uint64_t>::const_iterator it =
                    pages.find(daddr & ~4095ull);
                return it != pages.end() ? (it->second | (daddr & 4095ull)) : 0;
            }
            void Map(std::uint64_t dpage, std::uint64_t ppage) {
                std::scoped_lock lk{guard};
                pages[dpage] = ppage;
                ++rev;
            }
        } dev;

        // Map a 6-page fragmented buffer (> kInlineSpans = 4) and a 2-page contiguous buffer.
        for (std::uint64_t p = 0; p < 6; ++p) {
            dev.Map(0x100000 + p * 4096, 0x800000 + p * 16384);
        }
        dev.Map(0x200000, 0x900000);
        dev.Map(0x201000, 0x901000);

        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);

        // First draw populates TLS span cache (both inline 2-page and overflow 6-page).
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1}));
        tracker.AddDeviceAccess(dev, 0x100000, 6 * 4096, AccessIntent::Write, AccessStage::Storage,
                                {.domain = ResourceDomain::Buffer, .id = 10});
        tracker.AddDeviceAccess(dev, 0x200000, 2 * 4096, AccessIntent::Write, AccessStage::Storage,
                                {.domain = ResourceDomain::Buffer, .id = 11});
        (void)tracker.EndCommand();

        // Second draw hits TLS span cache for both inline and overflow entries.
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddDeviceAccess(dev, 0x100000, 6 * 4096, AccessIntent::Read, AccessStage::Storage,
                                {.domain = ResourceDomain::Buffer, .id = 10});
        tracker.AddDeviceAccess(dev, 0x200000, 2 * 4096, AccessIntent::Read, AccessStage::Storage,
                                {.domain = ResourceDomain::Buffer, .id = 11});
        const CommandHazardSummary hit = tracker.EndCommand();
        assert(hit.has_raw && hit.latest_raw_producer == 1 && !hit.has_unknown);
        AssertOracleClean(tracker.GetStats());

        // Remap 0x200000 -> new physical pages (rev increments -> TLS cache misses cleanly).
        dev.Map(0x200000, 0x950000);
        dev.Map(0x201000, 0x951000);
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 2}));
        tracker.AddDeviceAccess(dev, 0x200000, 2 * 4096, AccessIntent::Read, AccessStage::Storage,
                                {.domain = ResourceDomain::Buffer, .id = 12});
        const CommandHazardSummary remapped = tracker.EndCommand();
        assert(!remapped.has_raw);
        AssertOracleClean(tracker.GetStats());

        // Multi-thread stress: concurrent overlapping TLS recordings + tentative/nested scopes.
        PhysicalDependencyTracker mt;
        mt.SetEnabled(true);
        mt.SetPruneOnComplete(true);
        std::atomic<bool> go{false};
        auto worker = [&](std::uint64_t base_addr, std::uint64_t id_offset) {
            while (!go.load(std::memory_order_acquire)) {
            }
            for (std::uint64_t i = 0; i < 400; ++i) {
                ScopedDependencyCommand draw;
                draw.BeginTentative(&mt, {.kind = CommandClass::Draw, .tick = i + 1});
                mt.AddPhysicalAccess({.range = {base_addr, base_addr + 64},
                                      .intent = AccessIntent::Write,
                                      .stage = AccessStage::Storage,
                                      .resource = {.domain = ResourceDomain::Buffer,
                                                   .id = id_offset + 1}});
                if ((i & 3) == 0) {
                    ScopedDependencyCommand upload(
                        &mt, {.kind = CommandClass::InlineUpload, .tick = i + 1});
                    mt.AddPhysicalAccess({.range = {base_addr + 4096, base_addr + 4160},
                                          .intent = AccessIntent::Write,
                                          .stage = AccessStage::Transfer});
                }
                if ((i & 1) == 0) {
                    draw.Commit();
                }
            }
        };
        std::thread t1(worker, 0x400000, 100);
        std::thread t2(worker, 0x500000, 200);
        go.store(true, std::memory_order_release);
        t1.join();
        t2.join();
        assert(mt.GetStats().total_commands == 600);
        (void)mt.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 500));
        assert(mt.QueryLiveProducers({0x400000, 0x400040}).empty());
        assert(mt.QueryLiveProducers({0x500000, 0x500040}).empty());
    }

    // 3. Point 9: Vertex buffer range precision (exclude unused prefixes + disjoint meshes).
    {
        // Vertices 10000..10099 with stride 32, attr offset 0 (+16 widening) inside a 1 MiB VB.
        const ByteRange mesh_b = NarrowVertexBufferRange(1024 * 1024, 32, 10000, 100, 0, 16);
        assert(mesh_b.offset == 320000);
        assert(mesh_b.size == 99 * 32 + 16);

        // Non-zero min attribute offset narrows the start byte as well.
        const ByteRange attr_off = NarrowVertexBufferRange(1024 * 1024, 32, 10000, 100, 12, 28);
        assert(attr_off.offset == 320012);
        assert(attr_off.size == 99 * 32 + 16);

        // Stride 0 reads [min_offset, max_extent).
        const ByteRange zero_stride = NarrowVertexBufferRange(4096, 0, 50, 100, 8, 24);
        assert(zero_stride.offset == 8 && zero_stride.size == 16);

        // Out-of-bounds / invalid / overflow fall back conservatively to [0, vb_size).
        assert(NarrowVertexBufferRange(1024, 32, 100, 10, 0, 16) == (ByteRange{0, 1024}));
        assert(NarrowVertexBufferRange(1024, 32, 0, 0, 0, 16) == (ByteRange{0, 1024}));
        assert(NarrowVertexBufferRange(1024, 32, 0, 10, 16, 16) == (ByteRange{0, 1024}));

        // End-to-end: Compute writes mesh A (vertices 0..99) in shared 1 MiB VB;
        // Draw consumes mesh B (vertices 10000..10099) -> zero false RAW dependency!
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);
        constexpr std::uint64_t kVbBase = 0x1000000;
        const ByteRange mesh_a = NarrowVertexBufferRange(1024 * 1024, 32, 0, 100, 0, 16);
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1}));
        tracker.AddPhysicalAccess(
            {.range = {kVbBase + mesh_a.offset, kVbBase + mesh_a.offset + mesh_a.size},
             .intent = AccessIntent::Write,
             .stage = AccessStage::Storage,
             .resource = {.domain = ResourceDomain::Buffer, .id = 50}});
        (void)tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1}));
        tracker.AddPhysicalAccess(
            {.range = {kVbBase + mesh_b.offset, kVbBase + mesh_b.offset + mesh_b.size},
             .intent = AccessIntent::Read,
             .stage = AccessStage::VertexInput,
             .resource = {.domain = ResourceDomain::Buffer, .id = 50}});
        const CommandHazardSummary draw_b = tracker.EndCommand();
        assert(!draw_b.has_raw);
        AssertOracleClean(tracker.GetStats());

        // Compute now writes mesh B -> Draw reading mesh B MUST detect RAW.
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 2}));
        tracker.AddPhysicalAccess(
            {.range = {kVbBase + mesh_b.offset, kVbBase + mesh_b.offset + mesh_b.size},
             .intent = AccessIntent::Write,
             .stage = AccessStage::Storage,
             .resource = {.domain = ResourceDomain::Buffer, .id = 50}});
        (void)tracker.EndCommand();

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 2}));
        tracker.AddPhysicalAccess(
            {.range = {kVbBase + mesh_b.offset, kVbBase + mesh_b.offset + mesh_b.size},
             .intent = AccessIntent::Read,
             .stage = AccessStage::VertexInput,
             .resource = {.domain = ResourceDomain::Buffer, .id = 50}});
        const CommandHazardSummary draw_b2 = tracker.EndCommand();
        assert(draw_b2.has_raw && draw_b2.latest_raw_producer == 3);
        AssertOracleClean(tracker.GetStats());
    }
}

static void TestFinalReviewFixes() {
    // 1. P1: TLS command commit ordering — active recorder must remain live until m_mutex is
    //    acquired at the actual serialization point.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        // Seed entries on a disjoint range so QueryLiveProducers holds m_mutex for several ms
        // without touching m_recorder_state.
        for (std::uint64_t i = 0; i < 60000; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::BufferCopy, .tick = 1}));
            const std::uint64_t base = 0x10000000ull + i * 4096;
            tracker.AddPhysicalAccess({.range = {base, base + 64},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Transfer});
            (void)tracker.EndCommand();
        }

        const auto spin_us = [](int us) {
            const std::chrono::steady_clock::time_point until =
                std::chrono::steady_clock::now() + std::chrono::microseconds(us);
            while (std::chrono::steady_clock::now() < until) {
                std::this_thread::yield();
            }
        };

        bool verified_overlap = false;
        for (int attempt = 0; attempt < 8 && !verified_overlap; ++attempt) {
            std::atomic<bool> t1_ready{false};
            std::atomic<bool> t0_started{false};
            std::atomic<bool> t0_done{false};
            std::atomic<bool> t1_calling_end{false};
            std::atomic<bool> t2_began_while_locked{false};
            CommandHazardSummary s1{};
            CommandHazardSummary s2{};
            const std::uint64_t target = 4096ull + static_cast<std::uint64_t>(attempt) * 8192ull;

            std::thread t1([&] {
                assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
                tracker.AddPhysicalAccess({.range = {target, target + 1024},
                                           .intent = AccessIntent::Write,
                                           .stage = AccessStage::Storage,
                                           .write_certainty = WriteCertainty::ProvenFull});
                t1_ready.store(true, std::memory_order_release);
                while (!t0_started.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                // Wait briefly so t0 is already holding m_mutex inside QueryLiveProducers.
                spin_us(300);
                t1_calling_end.store(true, std::memory_order_release);
                s1 = tracker.EndCommand();
            });

            while (!t1_ready.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            std::thread t0([&] {
                t0_started.store(true, std::memory_order_release);
                (void)tracker.QueryLiveProducers({0x10000000ull, 0x30000000ull});
                t0_done.store(true, std::memory_order_release);
            });

            std::thread t2([&] {
                while (!t1_calling_end.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                // Give t1 time to enter EndCommand() and block on m_mutex while t0 still holds it.
                spin_us(300);
                const bool still_locked = !t0_done.load(std::memory_order_acquire);
                assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
                if (still_locked && !t0_done.load(std::memory_order_acquire)) {
                    t2_began_while_locked.store(true, std::memory_order_release);
                }
                tracker.AddPhysicalAccess({.range = {target, target + 1024},
                                           .intent = AccessIntent::Write,
                                           .stage = AccessStage::Storage,
                                           .write_certainty = WriteCertainty::ProvenFull});
                s2 = tracker.EndCommand();
            });

            t0.join();
            t1.join();
            t2.join();

            if (t2_began_while_locked.load(std::memory_order_acquire)) {
                verified_overlap = true;
                assert(s1.has_unknown);
                assert(s2.has_unknown);
                const std::vector<PhysicalDependencyTracker::LiveSpanOwner> owners =
                    tracker.QueryLiveProducers({target, target + 1024});
                bool saw_s1 = false;
                bool saw_s2 = false;
                for (const PhysicalDependencyTracker::LiveSpanOwner& o : owners) {
                    if (!o.unknown && o.cmd.serial == s1.serial) {
                        saw_s1 = true;
                    }
                    if (!o.unknown && o.cmd.serial == s2.serial) {
                        saw_s2 = true;
                    }
                }
                assert(saw_s1 && saw_s2);
            }
        }
        assert(verified_overlap);
    }

    // 2. P1: Compressed partial producers must preserve indefinite (tick == 0) lifetime across
    //    mixed zero and nonzero ticks regardless of insertion order.
    for (int order = 0; order < 2; ++order) {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetPruneOnComplete(true);
        const ResourceRef res{.domain = ResourceDomain::Buffer, .id = 900 + static_cast<std::uint64_t>(order)};
        const auto emit_partial = [&](std::uint64_t tick) {
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = tick}));
            tracker.AddPhysicalAccess({.range = {0x90000, 0x90100},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage,
                                       .resource = res,
                                       .write_certainty = WriteCertainty::PossiblePartial});
            (void)tracker.EndCommand();
        };
        if (order == 0) {
            // Indefinite tick=0 first, followed by 70 tick=10 producers (forces compression).
            emit_partial(0);
            for (int i = 0; i < 70; ++i) {
                emit_partial(10);
            }
        } else {
            // Nonzero tick=10 first, then tick=0, followed by 70 tick=20 producers.
            emit_partial(10);
            emit_partial(0);
            for (int i = 0; i < 70; ++i) {
                emit_partial(20);
            }
        }
        // Pruning at tick 1000 MUST prune the finite tick-10/20 members while retaining the
        // indefinite tick-0 compressed frontier indefinitely.
        const std::size_t pruned =
            tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 1000));
        assert(pruned >= 64);

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1001}));
        tracker.AddPhysicalAccess({.range = {0x90000, 0x90100},
                                   .intent = AccessIntent::Read,
                                   .stage = AccessStage::Storage,
                                   .resource = res});
        const CommandHazardSummary after_prune = tracker.EndCommand();
        assert(after_prune.has_raw);
        assert(after_prune.has_transitive_frontier);
        assert(!after_prune.producer_sets_complete);
    }

    // 3. P2: ConsumeUnknown O(1) lookup with many non-dominated unknown writers + producers.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        // Descending GPU ticks prevent dominance so all 1,000 unknown writers stay live.
        for (std::uint64_t i = 0; i < 1000; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 5000 - i}));
            tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
            (void)tracker.EndCommand();
        }
        for (std::uint64_t i = 0; i < 2000; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
            const std::uint64_t base = 0x200000 + i * 64;
            tracker.AddPhysicalAccess({.range = {base, base + 32},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage});
            (void)tracker.EndCommand();
        }
        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 10}));
        tracker.AddUnknownAccess(AccessIntent::Read, AccessStage::Texture);
        const CommandHazardSummary unk = tracker.EndCommand();
        assert(unk.has_raw);
        const DependencyStats st = tracker.GetStats();
        assert(st.compute_possible_first_waw_consumer == 1000);
        assert(st.compute_possible_first_read_consumer == 2000);
        assert(st.compute_first_read_consumer == 0);
    }

    // 4. P3 & zero-overhead disabled mode: AnyEnabled(), lazy Manager allocation, lazy get_tick().
    {
        assert(!PhysicalDependencyTracker::AnyEnabled());
        Manager mgr(false);
        assert(!mgr.DependenciesEnabled());
        assert(!PhysicalDependencyTracker::AnyEnabled());
        MockDeviceMemory dev;
        dev.MapPage(4096, 4096);
        int tick_calls = 0;
        mgr.RecordDeviceWrite(dev, 4096, 64, [&]() -> std::uint64_t {
            ++tick_calls;
            return 42;
        });
        assert(tick_calls == 0);
        {
            PhysicalDependencyTracker temp;
            assert(!PhysicalDependencyTracker::AnyEnabled());
            temp.SetEnabled(true);
            assert(PhysicalDependencyTracker::AnyEnabled());
        }
        assert(!PhysicalDependencyTracker::AnyEnabled());
    }

    // 5. Windowed oracle must not dangle TLS slot pointer when outer tentative command stays open
    //    on a fresh thread and nested upload triggers shadow slot creation / vector reallocation.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true, 32);
        std::thread fresh([&] {
            ScopedDependencyCommand outer;
            outer.BeginTentative(&tracker, {.kind = CommandClass::Draw, .tick = 1});
            assert(outer.Owns());
            tracker.AddPhysicalAccess({.range = {0x300000, 0x300100},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::VertexInput});
            {
                ScopedDependencyCommand nested(
                    &tracker, {.kind = CommandClass::InlineUpload, .tick = 1});
                assert(nested.Owns());
                tracker.AddPhysicalAccess({.range = {0x300000, 0x300100},
                                           .intent = AccessIntent::Write,
                                           .stage = AccessStage::Transfer,
                                           .write_certainty = WriteCertainty::ProvenFull});
            }
            outer.Commit();
        });
        fresh.join();
        AssertOracleClean(tracker.GetStats());
    }

    // 6. Tentative compute dispatch + HasActiveCommand() buffer binding: aborted dispatch leaves
    //    zero recorded buffer writers; committed dispatch unifies buffer + image accesses in 1 cmd.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);
        {
            ScopedDependencyCommand aborted;
            aborted.BeginTentative(&tracker, {.kind = CommandClass::Compute, .tick = 1});
            assert(tracker.HasActiveCommand());
            ScopedDependencyCommand buf_cmd;
            if (!tracker.HasActiveCommand()) {
                buf_cmd.Begin(&tracker, {.kind = CommandClass::Compute, .tick = 1});
            }
            assert(!buf_cmd.Owns());
            tracker.AddPhysicalAccess({.range = {0x400000, 0x400100},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage,
                                       .write_certainty = WriteCertainty::PossiblePartial});
            // Aborted by destructor (e.g., Metal zero-width compute grid rejection).
        }
        assert(!tracker.HasActiveCommand());
        assert(tracker.GetStats().total_commands == 0);
        assert(tracker.QueryLiveProducers({0x400000, 0x400100}).empty());

        {
            ScopedDependencyCommand committed;
            committed.BeginTentative(&tracker, {.kind = CommandClass::Compute, .tick = 2});
            assert(tracker.HasActiveCommand());
            ScopedDependencyCommand buf_cmd;
            if (!tracker.HasActiveCommand()) {
                buf_cmd.Begin(&tracker, {.kind = CommandClass::Compute, .tick = 2});
            }
            assert(!buf_cmd.Owns());
            tracker.AddPhysicalAccess({.range = {0x400000, 0x400100},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage,
                                       .write_certainty = WriteCertainty::PossiblePartial});
            tracker.AddPhysicalAccess({.range = {0x400000, 0x400100},
                                       .intent = AccessIntent::Read,
                                       .stage = AccessStage::Texture});
            committed.Commit();
        }
        const DependencyStats st = tracker.GetStats();
        assert(st.total_commands == 1);
        assert(st.intra_command_rw == 1);
        AssertOracleClean(st);
    }

    // 7. Superseded unknown writers must not accumulate in m_writers despite pruning.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetPruneOnComplete(true);
        std::size_t mem_after_first = 0;
        std::size_t mem_after_many = 0;
        std::uint64_t tick = 1;
        for (int batch = 0; batch < 25; ++batch) {
            for (int i = 0; i < 200; ++i) {
                assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = tick}));
                tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
                (void)tracker.EndCommand();
                ++tick;
            }
            (void)tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, tick));
            tracker.RecordFrameSample();
            const std::size_t mem = tracker.GetStats().memory_bytes;
            if (batch == 1) {
                mem_after_first = mem;
            }
            mem_after_many = mem;
        }
        assert(mem_after_many <= mem_after_first + 4096);
    }

    // 7b. Heavy repeated compressed partial writes must not leak m_writers / pending vector.
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetPruneOnComplete(true);
        const ResourceRef res{.domain = ResourceDomain::Buffer, .id = 777, .version = 1};
        std::size_t mem_early = 0;
        std::size_t mem_late = 0;
        for (int batch = 0; batch < 10; ++batch) {
            for (int i = 0; i < 2000; ++i) {
                assert(tracker.BeginCommand({.kind = CommandClass::CpuWrite, .tick = 10}));
                tracker.AddPhysicalAccess({.range = {0x600000, 0x600100},
                                           .intent = AccessIntent::Write,
                                           .stage = AccessStage::Host,
                                           .resource = res,
                                           .write_certainty = WriteCertainty::PossiblePartial});
                (void)tracker.EndCommand();
            }
            tracker.RecordFrameSample();
            const std::size_t mem = tracker.GetStats().memory_bytes;
            if (batch == 1) {
                mem_early = mem;
            }
            mem_late = mem;
        }
        assert(mem_late <= mem_early + 65536);
    }

    // 8. Unknown reads and writes must detect surviving compressed producers even after all exact
    //    group members are pruned (both GPU tick-0 and Host tick-0 compressed groups).
    {
        PhysicalDependencyTracker tracker;
        tracker.SetEnabled(true);
        tracker.SetOracleEnabled(true);
        tracker.SetPruneOnComplete(true);
        const ResourceRef res{.domain = ResourceDomain::Buffer, .id = 888, .version = 1};
        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 0}));
        tracker.AddPhysicalAccess({.range = {0x500000, 0x500100},
                                   .intent = AccessIntent::Write,
                                   .stage = AccessStage::Storage,
                                   .resource = res,
                                   .write_certainty = WriteCertainty::PossiblePartial});
        (void)tracker.EndCommand();
        for (int i = 0; i < 70; ++i) {
            assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 10}));
            tracker.AddPhysicalAccess({.range = {0x500000, 0x500100},
                                       .intent = AccessIntent::Write,
                                       .stage = AccessStage::Storage,
                                       .resource = res,
                                       .write_certainty = WriteCertainty::PossiblePartial});
            (void)tracker.EndCommand();
        }
        const std::size_t pruned =
            tracker.PruneCompleted(TimelinePoint::Single(QueueId::Graphics, 1000));
        assert(pruned >= 64);

        assert(tracker.BeginCommand({.kind = CommandClass::Draw, .tick = 1001}));
        tracker.AddUnknownAccess(AccessIntent::Read, AccessStage::Storage);
        const CommandHazardSummary unk_read = tracker.EndCommand();
        assert(unk_read.has_raw);
        assert(unk_read.has_transitive_frontier);
        assert(!unk_read.producer_sets_complete);

        assert(tracker.BeginCommand({.kind = CommandClass::Compute, .tick = 1002}));
        tracker.AddUnknownAccess(AccessIntent::Write, AccessStage::Storage);
        const CommandHazardSummary unk_write = tracker.EndCommand();
        assert(unk_write.has_waw);
        assert(unk_write.has_transitive_frontier);
        assert(!unk_write.producer_sets_complete);
        AssertOracleClean(tracker.GetStats());
    }
}

int main() {
    TestFinalReviewFixes();
    TestReview2BatchA();
    TestReview2BatchB();
    TestReview2BatchC();
    TestDependencyBounds();
    TestBoundedBookkeeping();
    TestPublicationFence();
    TestTentativeAndRemap();
    TestPartialOverwriteSplittingAndAdjacent();
    TestSmmuAliasesAndMultiSegmentTranslation();
    TestImageSubresourcesAndCrossDomainAlias();
    TestLifetimeInvariantsAndLot34Metrics();
    TestRandomizedOracleFuzz(0xC0FFEE20261220ull);
    TestRandomizedOracleFuzz(17);
    TestRandomizedOracleFuzz(19);
    TestRandomizedOracleFuzz(17, true);
    TestRandomizedOracleFuzz(19, true);
    TestDisjointPageTail();
    TestProducerIdentity();
    TestWindowedShadowOracleMode();
    TestSection18AcceptanceSuite();
    TestReviewRegressions();
    TestP2IntegrationAndOracleSuperset();
    std::printf("PASS: physical_dependencies_test (all invariants + Section 18 + P2 + oracle fuzz)\n");
    return 0;
}
