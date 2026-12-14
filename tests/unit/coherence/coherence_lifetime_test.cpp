// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Standalone ROM-less unit tests for G1.1 (T10 ResourceLifetimeManager) and
// G1.3 (Active Coherency Manager, contract invariants I1-I7 & section 5.7).

// These standalone checks must also run in Release builds.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <unordered_map>
#include <vector>

#include "yuzu_common/range_sets.inc"
#include "yuzu_video_core/coherence/manager.h"
#include "yuzu_video_core/lifetime/resource_lifetime.h"

namespace {

using namespace VideoCommon;
using namespace VideoCommon::Coherence;

struct TrackedObject {
    int id = 0;
    std::vector<int>* destroyed_log = nullptr;

    TrackedObject() = default;
    TrackedObject(int id_, std::vector<int>* log_) : id(id_), destroyed_log(log_) {}
    ~TrackedObject() {
        if (destroyed_log && id != 0) {
            destroyed_log->push_back(id);
        }
    }
    TrackedObject(TrackedObject&& o) noexcept : id(o.id), destroyed_log(o.destroyed_log) {
        o.id = 0;
        o.destroyed_log = nullptr;
    }
    TrackedObject& operator=(TrackedObject&& o) noexcept {
        if (this != &o) {
            if (destroyed_log && id != 0) {
                destroyed_log->push_back(id);
            }
            id = o.id;
            destroyed_log = o.destroyed_log;
            o.id = 0;
            o.destroyed_log = nullptr;
        }
        return *this;
    }
    TrackedObject(const TrackedObject&) = delete;
    TrackedObject& operator=(const TrackedObject&) = delete;
};

struct FakeDeviceMemory {
    std::unordered_map<std::uint64_t, std::uint64_t> page_map; // daddr_page -> phys_page

    void MapPage(std::uint64_t daddr, std::uint64_t phys) {
        page_map[daddr >> 12] = phys >> 12;
    }

    std::uint64_t GetPhysicalRawAddressFromDAddr(std::uint64_t daddr) const {
        const auto it = page_map.find(daddr >> 12);
        if (it == page_map.end()) {
            return 0;
        }
        return (it->second << 12) | (daddr & 0xFFFu);
    }
};

void TestMultiQueueTimelineLifetime() {
    ResourceLifetimeManager mgr;
    std::atomic<std::uint64_t> gfx_cur{1};
    std::atomic<std::uint64_t> gfx_done{0};
    std::atomic<std::uint64_t> cmp_cur{1};
    std::atomic<std::uint64_t> cmp_done{0};

    std::uint64_t polled_gfx = 0;
    mgr.BindQueueAtomics(QueueId::Graphics, &gfx_cur, &gfx_done, [&]() -> std::uint64_t {
        gfx_done.store(polled_gfx, std::memory_order_release);
        return polled_gfx;
    });
    mgr.BindQueueAtomics(QueueId::AsyncCompute, &cmp_cur, &cmp_done);

    std::vector<int> freed;
    // Object 1 references Graphics tick 1 and AsyncCompute tick 1.
    TimelineDestructionQueue<TrackedObject, 8> queue(&mgr);
    queue.Push(TrackedObject{1, &freed}, 4096);

    // Advance Graphics to tick 2 (tick 1 done), AsyncCompute still at 0 -> MUST NOT free yet (I4)!
    gfx_cur.store(2, std::memory_order_release);
    gfx_done.store(1, std::memory_order_release);
    assert(queue.Tick(false) == 0);
    assert(freed.empty());
    assert(mgr.GetStats().pending_bytes == 4096);

    // Push object 2 referencing only Graphics tick 2 (no AsyncCompute dependency).
    queue.PushAt(TimelinePoint::Single(QueueId::Graphics, 2), TrackedObject{2, &freed}, 8192);
    assert(mgr.GetStats().pending_bytes == 12288);

    // Graphics completes tick 2 via poll refresh -> object 2 frees immediately even while object 1 waits on AsyncCompute!
    polled_gfx = 2;
    assert(queue.Tick(true) == 1);
    assert(freed.size() == 1 && freed[0] == 2);
    assert(mgr.GetStats().pending_bytes == 4096);

    // AsyncCompute completes tick 1 -> object 1 frees immediately (no 8-frame delay!).
    cmp_done.store(1, std::memory_order_release);
    assert(queue.Tick(false) == 1);
    assert(freed.size() == 2 && freed[1] == 1);
    assert(mgr.GetStats().pending_bytes == 0);
    assert(mgr.GetStats().pending_objects == 0);
}

void TestTimelineRebindAndRetirementOrder() {
    ResourceLifetimeManager mgr;
    std::atomic<std::uint64_t> current{1}, done{0};
    mgr.BindQueueAtomics(QueueId::Graphics, &current, &done);
    std::uint64_t completed = 0;
    mgr.BindQueue(QueueId::Graphics, [] { return 3; }, [&] { return completed; });
    // The old timeline may be reused after rebinding.
    current = done = 100;
    std::vector<int> freed;
    TimelineDestructionQueue<TrackedObject> queue(&mgr);
    queue.Push(TrackedObject{3, &freed});
    queue.PushAt(TimelinePoint::Single(QueueId::Graphics, 1), TrackedObject{1, &freed});
    queue.PushAt(TimelinePoint::Single(QueueId::Graphics, 2), TrackedObject{2, &freed});
    assert(queue.Tick(true) == 0);
    completed = 2;
    assert(queue.Tick(true) == 2);
    assert(queue.PendingCount() == 1);
    completed = 3;
    assert(queue.Tick(true) == 1);
    assert(freed.size() == 3 && freed.back() == 3);
}

void TestParallelBatchRecorderLeaseAndBudget() {
    ResourceLifetimeManager mgr;
    mgr.UpdateTimeline(QueueId::Graphics, 5, 5);
    mgr.SetMemoryBudget(MemoryBudget{.soft_limit_bytes = 1000, .hard_limit_bytes = 2000});
    mgr.SetLiveTrackedBytes(500);
    assert(mgr.EvaluatePressure() == MemoryPressure::Normal);
    mgr.SetLiveTrackedBytes(1500);
    assert(mgr.EvaluatePressure() == MemoryPressure::SoftLimit);
    mgr.SetLiveTrackedBytes(2500);
    assert(mgr.EvaluatePressure() == MemoryPressure::HardLimit);

    bool destroyed = false;
    {
        // Simulate a T2 worker recording a batch while another thread retires a resource.
        auto lease = mgr.AcquireBatchLease();
        assert(mgr.ActiveRecorders() == 1);
        mgr.RetireCurrent([&] { destroyed = true; }, 1024);

        // Even though timeline tick 5 is complete, active batch lease MUST hold destruction (I4)!
        assert(mgr.Collect(false) == 0);
        assert(!destroyed);
    }
    assert(mgr.ActiveRecorders() == 0);
    // Once the lease ends and tick is complete, resource is freed immediately.
    assert(mgr.Collect(false) == 1);
    assert(destroyed);
}

void TestFallbackRingWithoutManager() {
    TimelineDestructionQueue<TrackedObject, 4> queue(nullptr);
    std::vector<int> freed;
    queue.Push(TrackedObject{99, &freed});
    for (int i = 0; i < 3; ++i) {
        assert(queue.Tick() == 0);
        assert(freed.empty());
    }
    assert(queue.Tick() == 1);
    assert(freed.size() == 1 && freed[0] == 99);
}

void TestCoherenceInvariantsI1ToI7() {
    ResourceLifetimeManager lifetime;
    lifetime.UpdateTimeline(QueueId::Graphics, 10, 8);
    Manager cm(&lifetime);

    const PhysRange r_part1{0x10000, 16};  // [0x000, 0x010) on page 0x10
    const PhysRange r_part2{0x10010, 16};  // [0x010, 0x020) on same 64B word!
    const PhysRange r_other{0x10080, 64};  // [0x080, 0x0C0) on different 64B word, same 4 KiB page!
    const PhysRange r_clean{0x50000, 64};  // Untouched 64 KiB block

    // Fast path: untouched region is lock-free false.
    assert(!cm.MayBeGpuWritten(r_clean));
    assert(!cm.HasGpuDataExact(r_part1));

    // GPU writes [0x10000, 0x10010) at Graphics tick 10 (still in flight vs completed tick 8).
    const TimelinePoint t10 = TimelinePoint::Single(QueueId::Graphics, 10);
    MemoryAccessSet acc;
    acc.writes.push_back(r_part1);
    const CoherencyDecision dec = cm.Declare(Agent::Gpu, acc, t10);
    assert(!dec.needs_alias_invalidation);
    assert(cm.MayBeGpuWritten(r_part1));
    assert(cm.HasGpuDataExact(r_part1));
    // Invariant I7: partial write must NOT mark sibling bytes [0x10010, 0x10020) or [0x10080, 0x100C0) as GPU-written!
    assert(!cm.HasGpuDataExact(r_part2));
    assert(!cm.HasGpuDataExact(r_other));
    assert(!cm.MayBeGpuWritten(r_clean));

    // Invariant I1: guest read before tick 10 completes must see Pending + needs_timeline_wait + needs_guest_download.
    const VisibilityAction v_before =
        cm.MakeVisible(r_part1, Agent::GuestCpu, TimelinePoint::Single(QueueId::Graphics, 9), true);
    assert(v_before.needs_timeline_wait);
    assert(v_before.needs_guest_download);
    assert(v_before.state == RepresentationState::Pending);
    assert(cm.HasGpuDataExact(r_part1)); // NOT cleared while still pending!

    // Once tick 10 completes and visibility is committed for [0x10000, 0x10008), only [0..8) clears (Invariant I7)!
    const VisibilityAction v_half =
        cm.MakeVisible(PhysRange{0x10000, 8}, Agent::GuestCpu, t10, true);
    assert(!v_half.needs_timeline_wait);
    assert(v_half.needs_guest_download);
    assert(v_half.state == RepresentationState::Valid);
    assert(!cm.HasGpuDataExact(PhysRange{0x10000, 8}));
    assert(cm.HasGpuDataExact(PhysRange{0x10008, 8})); // Second half still GPU-owned!

    // Invariant I2: CPU write to [0x10008, 0x10010) clears remaining GPU data.
    cm.OnAgentWrite(PhysRange{0x10008, 8}, Agent::GuestCpu);
    assert(!cm.HasGpuDataExact(r_part1));
    assert(cm.GetStats().active_gpu_pages == 0);

    // Invariant I3: mapping change bumps generation.
    const MappingGeneration g0 = cm.CurrentMappingGeneration();
    const MappingGeneration g1 = cm.OnMappingChanged(r_part1);
    assert(g1 > g0);

    // Invariant I5: SMMU aliases.
    FakeDeviceMemory mem;
    mem.MapPage(0x200000, 0x30000); // Alias A -> phys page 0x30
    mem.MapPage(0x400000, 0x30000); // Alias B -> phys page 0x30
    cm.OnAliasMapped(0x30);
    cm.OnAliasMapped(0x30); // Third view, then back to two.
    cm.OnAliasReleased(0x30);
    assert(cm.IsAliasedPage(0x30));

    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x200000, 32, t10);
    assert(cm.HasGpuDataExact(PhysRange{0x30000, 32}));
    assert(cm.GetStats().alias_invalidations >= 1);

    // Unmapping Alias A while Alias B still exists MUST NOT drop physical GPU data (Invariant I5)!
    cm.OnDeviceRange(mem, Manager::RangeEvent::Unmap, 0x200000, 4096);
    assert(cm.HasGpuDataExact(PhysRange{0x30000, 32}));

    // Once Alias B is released and unmapped, physical GPU data clears cleanly.
    cm.OnAliasReleased(0x30);
    assert(!cm.IsAliasedPage(0x30));
    cm.OnDeviceRange(mem, Manager::RangeEvent::Unmap, 0x400000, 4096);
    assert(!cm.HasGpuDataExact(PhysRange{0x30000, 32}));

    // WordManager 4 KiB page safety check (I7):
    // GPU writes [0x200000, 0x200010) on page 0x30.
    // CPU writes [0x200080, 0x200090) on the SAME 4 KiB page -> MUST NOT skip coarse flush!
    // CPU writes [0x201000, 0x201010) on a CLEAN 4 KiB page 0x31 -> CAN skip coarse flush!
    mem.MapPage(0x201000, 0x31000);
    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x200000, 16, t10);
    const auto same_page = cm.CheckDeviceCpuWrite(mem, 0x200080, 16, true, true, false);
    assert(!same_page.has_exact_gpu_data);
    assert(same_page.has_page_gpu_data);
    assert(!same_page.can_skip_coarse_flush);

    const auto clean_page = cm.CheckDeviceCpuWrite(mem, 0x201000, 16, true, true, false);
    assert(!clean_page.has_exact_gpu_data);
    assert(!clean_page.has_page_gpu_data);
    assert(clean_page.can_skip_coarse_flush);

    // Contract section 5.7: UnknownWrite conservative bound & partial clearing.
    const PhysRange ubound{0x80000, 0x4000};
    const TimelinePoint t20 = TimelinePoint::Single(QueueId::AsyncCompute, 20);
    cm.RecordUnknownWrite(ubound, t20);
    assert(cm.MayBeGpuWritten(PhysRange{0x81000, 64}));
    assert(cm.HasGpuDataExact(PhysRange{0x81000, 64}));
    assert(cm.PendingWrites(PhysRange{0x81000, 64}) == t20);

    // Partial download of middle [0x81000, 0x82000) preserves tails [0x80000, 0x81000) and [0x82000, 0x84000).
    const VisibilityAction v_unk = cm.MakeVisible(PhysRange{0x81000, 0x1000}, Agent::GuestCpu, t20, true);
    assert(v_unk.covered_by_unknown_write);
    assert(!v_unk.needs_timeline_wait);
    assert(!cm.HasGpuDataExact(PhysRange{0x81000, 0x1000}));
    assert(cm.HasGpuDataExact(PhysRange{0x80000, 64}));
    assert(cm.HasGpuDataExact(PhysRange{0x83F00, 64}));

    // Overlapping async download vs newer GPU write (regression test for WriteBlockForGpuReadback race):
    // Write #1 at tick 10, Write #2 at tick 12 -> completing tick 10 MUST NOT clear Write #2!
    const PhysRange r_overlap{0x60000, 128};
    const TimelinePoint t12 = TimelinePoint::Single(QueueId::Graphics, 12);
    cm.OnAgentWrite(r_overlap, Agent::Gpu, t10);
    cm.OnAgentWrite(r_overlap, Agent::Gpu, t12);
    const VisibilityAction v_stale = cm.MakeVisible(r_overlap, Agent::GuestCpu, t10, true);
    assert(v_stale.needs_timeline_wait);
    assert(v_stale.state == RepresentationState::Pending);
    assert(cm.HasGpuDataExact(r_overlap));
    const VisibilityAction v_final = cm.MakeVisible(r_overlap, Agent::GuestCpu, t12, true);
    assert(!v_final.needs_timeline_wait);
    assert(v_final.state == RepresentationState::Valid);
    assert(!cm.HasGpuDataExact(r_overlap));

    // Exact 4 KiB lock-free bitmap precision + zero-alloc FlatPageMap churn:
    // Writing page 0x10 must NOT mark neighboring page 0x11 in the same 64 KiB block!
    cm.OnAgentWrite(PhysRange{0x10000, 64}, Agent::Gpu, t10);
    assert(cm.MayBeGpuWritten(PhysRange{0x10000, 64}));
    assert(!cm.MayBeGpuWritten(PhysRange{0x11000, 64}));
    cm.OnAgentWrite(PhysRange{0x10000, 64}, Agent::GuestCpu);
    // Clearing the page clears the exact 4 KiB bitmap bit immediately.
    assert(!cm.MayBeGpuWritten(PhysRange{0x10000, 64}));

    // FlatPageMap backward-shift erase & slot reuse stress.
    FlatPageMap<int> flat;
    for (std::uint64_t round = 0; round < 4; ++round) {
        for (std::uint64_t k = 0; k < 200; ++k) {
            auto [ptr, ins] = flat.FindOrInsert(round * 1000 + k);
            assert(ins);
            *ptr = static_cast<int>(k);
        }
        assert(flat.Size() == 200);
        for (std::uint64_t k = 0; k < 200; k += 2) {
            assert(flat.Erase(round * 1000 + k));
        }
        assert(flat.Size() == 100);
        for (std::uint64_t k = 1; k < 200; k += 2) {
            const int* v = flat.Find(round * 1000 + k);
            assert(v != nullptr && *v == static_cast<int>(k));
            assert(flat.Erase(round * 1000 + k));
        }
        assert(flat.Size() == 0);
    }

    // Wave R1: unified lock-free device-space hints (gpu_write_history, compute_writes, gpu_modified_pages).
    assert(!cm.MayHaveGpuWriteHistory(0x100000, 4096));
    cm.MarkGpuWriteHistory(0x100000, 4096);
    assert(cm.MayHaveGpuWriteHistory(0x100000, 4096));
    assert(!cm.MayHaveGpuWriteHistory(0x200000, 4096));

    const std::uint64_t ce0 = cm.ComputeWriteEpoch();
    assert(!cm.MayHaveComputeWrites(0x300000, 4096));
    cm.MarkComputeWrite(0x300000, 4096);
    assert(cm.MayHaveComputeWrites(0x300000, 4096));
    assert(cm.ComputeWriteEpoch() > ce0);

    assert(!cm.AnyGpuModifiedDevicePages(0x400000, 4096));
    cm.AddBufferGpuModifiedRange(0x400000, 4096);
    assert(cm.AnyGpuModifiedDevicePages(0x400000, 4096));
    cm.SubtractBufferGpuModifiedRange(0x400000, 4096);
    assert(!cm.AnyGpuModifiedDevicePages(0x400000, 4096));

    // Wave R3: unified protected-download lanes (Buffer + Image).
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 2> p_ranges{
        std::pair<std::uint64_t, std::uint64_t>{0x500000, 128},
        std::pair<std::uint64_t, std::uint64_t>{0x500200, 128},
    };
    assert(!cm.AwaitsProtectedDownload(Manager::ProtectedDomain::Buffer, 0x500000, 64));
    cm.ProtectDownloads(Manager::ProtectedDomain::Buffer, p_ranges);
    assert(cm.AwaitsProtectedDownload(Manager::ProtectedDomain::Buffer, 0x500000, 64));
    assert(cm.AwaitsAnyProtectedDownload(0x500000, 64));
    assert(!cm.AwaitsProtectedDownload(Manager::ProtectedDomain::Image, 0x500000, 64));
    assert(cm.IsRangeProtected(Manager::ProtectedDomain::Buffer, 0x500000, 0x500080));
    assert(!cm.IsRangeProtected(Manager::ProtectedDomain::Buffer, 0x500000, 0x500100));

    // Releasing only the first sub-range MUST keep the page protected because the second sub-range
    // on the same 4 KiB page is still in flight!
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r_first{p_ranges[0]};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r_second{p_ranges[1]};
    cm.ReleaseProtectedDownloads(Manager::ProtectedDomain::Buffer, r_first);
    assert(cm.AwaitsProtectedDownload(Manager::ProtectedDomain::Buffer, 0x500200, 64));
    assert(!cm.IsRangeProtected(Manager::ProtectedDomain::Buffer, 0x500000, 0x500080));
    // Releasing the second sub-range clears the page completely.
    cm.ReleaseProtectedDownloads(Manager::ProtectedDomain::Buffer, r_second);
    assert(!cm.AwaitsProtectedDownload(Manager::ProtectedDomain::Buffer, 0x500000, 4096));

    // Switch 2 >4 GiB physical address support.
    const PhysRange hi_phys{0x1'8000'0000ull, 64};
    assert(!cm.MayBeGpuWritten(hi_phys));
    cm.OnAgentWrite(hi_phys, Agent::Gpu, t20);
    assert(cm.MayBeGpuWritten(hi_phys));
    assert(cm.HasGpuDataExact(hi_phys));
    cm.OnAgentWrite(hi_phys, Agent::GuestCpu);
    assert(!cm.HasGpuDataExact(hi_phys));
}

void TestPartialWrites() {
    Manager cm;
    FakeDeviceMemory mem;
    mem.MapPage(0x1000, 0x2000);
    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x1000, 4096);
    // A one-byte write can be reported twice, first by the fault and then by invalidation.
    for (int i = 0; i < 2; ++i) {
        const auto check = cm.CheckDeviceCpuWrite(mem, 0x1040, 1, i == 0, false, true);
        assert(check.has_exact_gpu_data == (i == 0));
        assert(check.has_page_gpu_data);
    }
    assert(cm.GetStats().verify_missed == 0);
    assert(cm.HasGpuDataExact({0x2041, 1}));
    cm.OnAgentWrite({0x2001, 4094}, Agent::GuestCpu);
    assert(!cm.HasGpuDataExact({0x2001, 4094}));
    assert(cm.HasGpuDataExact({0x2000, 1}));
    assert(cm.HasGpuDataExact({0x2fff, 1}));
    cm.OnAgentWrite({0x2000, 4096}, Agent::GuestCpu);
    assert(!cm.MayBeGpuWritten({0x2000, 4096}));
    cm.OnAgentWrite({0x203f, 2}, Agent::Gpu);
    assert(!cm.HasGpuDataExact({0x2000, 63}));
    assert(cm.HasGpuDataExact({0x203f, 1}));
    assert(cm.HasGpuDataExact({0x2040, 1}));
    assert(!cm.HasGpuDataExact({0x2041, 63}));
}

void TestConcurrentCoherenceStress() {
    ResourceLifetimeManager lifetime;
    lifetime.UpdateTimeline(QueueId::Graphics, 1, 0);
    Manager cm(&lifetime);

    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (std::uint64_t i = 0; i < 4000; ++i) {
            const std::uint64_t addr = 0x100000 + ((i & 63) * 0x1000) + ((i & 7) * 64);
            cm.OnAgentWrite(PhysRange{addr, 32}, Agent::Gpu,
                            TimelinePoint::Single(QueueId::Graphics, i + 1));
            if ((i & 3) == 0) {
                cm.OnAgentWrite(PhysRange{addr, 32}, Agent::GuestCpu);
            }
        }
        stop.store(true, std::memory_order_release);
    });

    std::thread reader([&] {
        std::uint64_t hits = 0;
        while (!stop.load(std::memory_order_acquire)) {
            for (std::uint64_t p = 0; p < 64; ++p) {
                const PhysRange r{0x100000 + p * 0x1000, 64};
                if (cm.MayBeGpuWritten(r)) {
                    hits += cm.HasGpuDataExact(r) ? 1 : 0;
                }
            }
        }
        (void)hits;
    });

    writer.join();
    reader.join();
}

void TestWaveR2BufferRangeRetirement() {
    Coherence::Manager cm;
    int page_add_count = 0;
    int page_sub_count = 0;
    cm.SetBufferGpuModifiedOnPages([&](std::uint64_t, std::uint64_t size, std::int32_t delta) {
        if (delta > 0) {
            page_add_count += static_cast<int>(size / 4096);
        } else if (delta < 0) {
            page_sub_count += static_cast<int>(size / 4096);
        }
    });

    // Two disjoint sub-ranges on the same 4 KiB page: page stays marked until both are subtracted.
    cm.AddBufferGpuModifiedRange(0x40000, 128);
    cm.AddBufferGpuModifiedRange(0x40200, 128);
    assert(page_add_count == 1);
    assert(page_sub_count == 0);
    assert(cm.HasBufferGpuModifiedRanges());
    assert(cm.AnyGpuModifiedDevicePages(0x40000, 4096));
    assert(cm.IsBufferRegionGpuModified(0x40000, 64));
    assert(!cm.IsBufferRegionGpuModified(0x40100, 64));

    cm.SubtractBufferGpuModifiedRange(0x40000, 128);
    assert(page_sub_count == 0);
    assert(cm.AnyGpuModifiedDevicePages(0x40000, 4096));
    assert(!cm.IsBufferRegionGpuModified(0x40000, 128));
    assert(cm.IsBufferRegionGpuModified(0x40200, 128));

    // Pending flush accumulation, coalescing, and download retirement preserving newer GPU writes.
    cm.AddBufferUncommittedGpuWrite(0x40200, 128);
    assert(cm.HasUncommittedBufferFlushes());
    cm.AccumulateBufferFlushes();
    assert(cm.HasCommittedBufferFlushes());
    // Newer overlapping write on [0x40240, 0x40280) must survive retirement of older download.
    cm.AddBufferUncommittedGpuWrite(0x40240, 64);
    cm.CoalesceCommittedBufferFlushes();
    cm.ClearCommittedBufferFlushes();

    std::vector<std::pair<std::uint64_t, std::uint64_t>> retired;
    cm.RetireBufferDownloadedRange(0x40200, 128, [&](std::uint64_t a, std::uint64_t b) {
        retired.emplace_back(a, b);
    });
    assert(retired.size() == 1);
    assert(retired[0].first == 0x40200 && retired[0].second == 0x40240);

    // Deferred subtract keeps lock-free device-page bitmap set until explicit Sync (DownloadBufferMemory).
    cm.CancelBufferPendingGpuRanges(0x40200, 128);
    assert(!cm.HasUncommittedBufferFlushes());
    cm.SubtractBufferGpuModifiedRangeDeferred(0x40200, 128);
    assert(page_sub_count == 1);
    assert(!cm.HasBufferGpuModifiedRanges());
    assert(cm.AnyGpuModifiedDevicePages(0x40000, 4096));
    cm.SyncBufferGpuModifiedDevicePages(0x40200, 128);
    assert(!cm.AnyGpuModifiedDevicePages(0x40000, 4096));

    // Protected download coverage query over GPU-modified buffer ranges.
    cm.AddBufferGpuModifiedRange(0x50000, 256);
    assert(!cm.IsBufferGpuModifiedRegionProtected(0x50000, 256));
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> prot{{{0x50000, 256}}};
    cm.ProtectDownloads(Coherence::Manager::ProtectedDomain::Buffer, prot);
    assert(cm.IsBufferGpuModifiedRegionProtected(0x50000, 256));
    cm.ReleaseProtectedDownloads(Coherence::Manager::ProtectedDomain::Buffer, prot);
    assert(!cm.IsBufferGpuModifiedRegionProtected(0x50000, 256));
}

void TestWaveR5QueryPageTracking() {
    Coherence::Manager cm;
    assert(!cm.AnyQueryActiveAsyncPages(0x60000, 4096));
    assert(!cm.AnyQueryProtectedResultPages(0x60000, 4096));
    assert(!cm.IsQueryHeldResultPage(0x60000));
    assert(!cm.AwaitsAnyProtectedDownload(0x60000, 16));

    cm.SetQueryActiveAsyncPage(0x60000);
    cm.SetQueryHeldResultPage(0x60000);
    cm.SetQueryProtectedResultPage(0x60000);
    assert(cm.AnyQueryActiveAsyncPages(0x60000, 16));
    assert(cm.AnyQueryProtectedResultPages(0x60000, 16));
    assert(cm.IsQueryHeldResultPage(0x60000));
    assert(cm.AwaitsAnyProtectedDownload(0x60000, 16));
    assert(!cm.AwaitsProtectedBufferOrImageDownload(0x60000, 16));

    cm.ClearQueryProtectedResultPage(0x60000);
    assert(!cm.AnyQueryProtectedResultPages(0x60000, 16));
    assert(!cm.AwaitsAnyProtectedDownload(0x60000, 16));
    assert(cm.IsQueryHeldResultPage(0x60000));

    cm.ClearQueryHeldResultPage(0x60000);
    cm.ClearQueryActiveAsyncPage(0x60000);
    assert(!cm.IsQueryHeldResultPage(0x60000));
    assert(!cm.AnyQueryActiveAsyncPages(0x60000, 4096));
}

} // namespace

int main() {
    TestMultiQueueTimelineLifetime();
    TestTimelineRebindAndRetirementOrder();
    TestParallelBatchRecorderLeaseAndBudget();
    TestFallbackRingWithoutManager();
    TestCoherenceInvariantsI1ToI7();
    TestPartialWrites();
    TestConcurrentCoherenceStress();
    TestWaveR2BufferRangeRetirement();
    TestWaveR5QueryPageTracking();
    std::printf("ALL G1 LIFETIME AND COHERENCE TESTS PASSED\n");
    return 0;
}
