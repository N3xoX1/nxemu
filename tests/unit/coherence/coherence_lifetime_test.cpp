// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Standalone ROM-less unit tests for G1.1 (T10 ResourceLifetimeManager) and
// G1.3 (Unified Memory Coherency Manager & Verify-mode physical tracking).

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

#include "common/range_sets.inc"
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
        const std::unordered_map<std::uint64_t, std::uint64_t>::const_iterator it =
            page_map.find(daddr >> 12);
        if (it == page_map.end()) {
            return 0;
        }
        return (it->second << 12) | (daddr & 0xFFFu);
    }
};

void TestTimelineLifetime() {
    ResourceLifetimeManager mgr;
    std::atomic<std::uint64_t> gfx_cur{1};
    std::atomic<std::uint64_t> gfx_done{0};

    std::uint64_t polled_gfx = 0;
    mgr.BindQueueAtomics(QueueId::Graphics, &gfx_cur, &gfx_done, [&]() -> std::uint64_t {
        gfx_done.store(polled_gfx, std::memory_order_release);
        return polled_gfx;
    });

    std::vector<int> freed;
    TimelineDestructionQueue<TrackedObject, 8> queue(&mgr);
    // Object 1 references Graphics tick 1.
    queue.Push(TrackedObject{1, &freed}, 4096);

    // Tick 1 not yet completed -> must stay alive (Invariant I4).
    assert(queue.Tick(false) == 0);
    assert(freed.empty());
    assert(mgr.GetStats().pending_bytes == 4096);

    // Advance Graphics current tick to 2 and push Object 2 referencing tick 2.
    gfx_cur.store(2, std::memory_order_release);
    queue.Push(TrackedObject{2, &freed}, 8192);
    assert(mgr.GetStats().pending_bytes == 12288);

    // Complete tick 1 -> only Object 1 frees immediately (no 8-frame delay).
    gfx_done.store(1, std::memory_order_release);
    assert(queue.Tick(false) == 1);
    assert(freed.size() == 1 && freed[0] == 1);
    assert(mgr.GetStats().pending_bytes == 8192);

    // Poll refresh completes tick 2 -> Object 2 frees immediately.
    polled_gfx = 2;
    assert(queue.Tick(true) == 1);
    assert(freed.size() == 2 && freed[1] == 2);
    assert(mgr.GetStats().pending_bytes == 0);
    assert(mgr.GetStats().pending_objects == 0);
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

void TestCoherenceVerifyAndAliases() {
    Manager cm(true);

    // Mapping generation increments monotonically.
    const std::uint64_t g0 = cm.OnMappingChanged();
    const std::uint64_t g1 = cm.OnMappingChanged();
    assert(g1 > g0);

    // Invariant I5: SMMU aliases + mapping invalidation must preserve physical GPU tracking.
    FakeDeviceMemory mem;
    mem.MapPage(0x200000, 0x30000); // Alias A -> phys page 0x30
    mem.MapPage(0x400000, 0x30000); // Alias B -> phys page 0x30
    cm.OnAliasMapped(0x30);
    cm.OnAliasMapped(0x30); // Third view, then back to two.
    cm.OnAliasReleased(0x30);
    assert(cm.IsAliasedPage(0x30));

    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x400000, 32);
    assert(cm.GetStats().alias_invalidations >= 1);
    assert(cm.GetStats().active_gpu_pages == 1);

    // Unmapping Alias A triggers RangeEvent::Unmap followed by cache InvalidateRegion (which calls
    // CheckDeviceCpuWrite under ScopedMappingInvalidation). Physical GPU data owned through Alias B
    // MUST remain intact!
    cm.OnDeviceRange(mem, Manager::RangeEvent::Unmap, 0x200000, 4096);
    {
        Manager::ScopedMappingInvalidation mapping_invalidation;
        const Manager::CpuWriteCheck inv =
            cm.CheckDeviceCpuWrite(mem, 0x200000, 4096, false, false, true);
        assert(!inv.has_exact_gpu_data);
    }
    assert(cm.GetStats().active_gpu_pages == 1);
    const Manager::CpuWriteCheck alias_b_still_live =
        cm.CheckDeviceCpuWrite(mem, 0x400000, 32, true, true, false);
    assert(alias_b_still_live.has_exact_gpu_data);

    // Once Alias B is released and unmapped, physical GPU data clears cleanly.
    cm.OnAliasReleased(0x30);
    assert(!cm.IsAliasedPage(0x30));
    cm.OnDeviceRange(mem, Manager::RangeEvent::Unmap, 0x400000, 4096);
    assert(cm.GetStats().active_gpu_pages == 0);

    // WordManager 4 KiB page safety check (I7):
    // GPU writes [0x200000, 0x200010) on page 0x30.
    // CPU writes [0x200080, 0x200090) on the SAME 4 KiB page -> MUST NOT skip coarse flush!
    // CPU writes [0x201000, 0x201010) on a CLEAN 4 KiB page 0x31 -> CAN skip coarse flush!
    mem.MapPage(0x201000, 0x31000);
    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x200000, 16);
    const Manager::CpuWriteCheck same_page =
        cm.CheckDeviceCpuWrite(mem, 0x200080, 16, true, true, false);
    assert(!same_page.has_exact_gpu_data);
    assert(same_page.has_page_gpu_data);
    assert(!same_page.can_skip_coarse_flush);

    const Manager::CpuWriteCheck clean_page =
        cm.CheckDeviceCpuWrite(mem, 0x201000, 16, true, true, false);
    assert(!clean_page.has_exact_gpu_data);
    assert(!clean_page.has_page_gpu_data);
    assert(clean_page.can_skip_coarse_flush);

    // Switch 2 >4 GiB physical address support.
    mem.MapPage(0x600000, 0x1'8000'0000ull);
    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x600000, 64);
    const Manager::CpuWriteCheck hi_check =
        cm.CheckDeviceCpuWrite(mem, 0x600000, 64, true, false, false);
    assert(hi_check.has_exact_gpu_data);
    const Manager::CpuWriteCheck hi_after =
        cm.CheckDeviceCpuWrite(mem, 0x600000, 64, false, false, false);
    assert(!hi_after.has_exact_gpu_data);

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

    // Wave R1: unified lock-free device-space hints.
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
    // on the same 4 KiB page is still in flight.
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r_first{p_ranges[0]};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> r_second{p_ranges[1]};
    cm.ReleaseProtectedDownloads(Manager::ProtectedDomain::Buffer, r_first);
    assert(cm.AwaitsProtectedDownload(Manager::ProtectedDomain::Buffer, 0x500200, 64));
    assert(!cm.IsRangeProtected(Manager::ProtectedDomain::Buffer, 0x500000, 0x500080));
    cm.ReleaseProtectedDownloads(Manager::ProtectedDomain::Buffer, r_second);
    assert(!cm.AwaitsProtectedDownload(Manager::ProtectedDomain::Buffer, 0x500000, 4096));
}

void TestPartialWrites() {
    Manager cm(true);
    FakeDeviceMemory mem;
    mem.MapPage(0x1000, 0x2000);
    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x1000, 4096);
    // A one-byte write can be reported twice, first by the fault and then by invalidation.
    for (int i = 0; i < 2; ++i) {
        const Manager::CpuWriteCheck check =
            cm.CheckDeviceCpuWrite(mem, 0x1040, 1, i == 0, false, true);
        assert(check.has_exact_gpu_data == (i == 0));
        assert(check.has_page_gpu_data);
    }
    assert(cm.GetStats().verify_missed == 0);
    // Neighbor byte 0x1041 is still GPU-written.
    assert(cm.CheckDeviceCpuWrite(mem, 0x1041, 1, true, true, false).has_exact_gpu_data);
    // Clear middle [0x1001, 0x1FFF) via guest download; edge bytes 0x1000 and 0x1FFF stay live.
    cm.OnDeviceRange(mem, Manager::RangeEvent::GuestDownload, 0x1001, 4094);
    assert(!cm.CheckDeviceCpuWrite(mem, 0x1001, 4094, false, true, false).has_exact_gpu_data);
    assert(cm.CheckDeviceCpuWrite(mem, 0x1000, 1, true, true, false).has_exact_gpu_data);
    assert(cm.CheckDeviceCpuWrite(mem, 0x1fff, 1, true, true, false).has_exact_gpu_data);
    cm.OnDeviceRange(mem, Manager::RangeEvent::GuestDownload, 0x1000, 4096);
    assert(cm.GetStats().active_gpu_pages == 0);
    // Cross-64-byte boundary write [0x103f, 0x1041).
    cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, 0x103f, 2);
    assert(!cm.CheckDeviceCpuWrite(mem, 0x1000, 63, false, true, false).has_exact_gpu_data);
    assert(cm.CheckDeviceCpuWrite(mem, 0x103f, 1, true, true, false).has_exact_gpu_data);
    assert(cm.CheckDeviceCpuWrite(mem, 0x1040, 1, true, true, false).has_exact_gpu_data);
    assert(!cm.CheckDeviceCpuWrite(mem, 0x1041, 63, false, true, false).has_exact_gpu_data);
}

void TestConcurrentCoherenceStress() {
    Manager cm(true);
    FakeDeviceMemory mem;
    for (std::uint64_t p = 0; p < 64; ++p) {
        mem.MapPage(0x100000 + p * 0x1000, 0x100000 + p * 0x1000);
    }

    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (std::uint64_t i = 0; i < 4000; ++i) {
            const std::uint64_t addr = 0x100000 + ((i & 63) * 0x1000) + ((i & 7) * 64);
            cm.OnDeviceRange(mem, Manager::RangeEvent::BufferGpuWrite, addr, 32);
            if ((i & 3) == 0) {
                cm.OnDeviceRange(mem, Manager::RangeEvent::GuestDownload, addr, 32);
            }
        }
        stop.store(true, std::memory_order_release);
    });

    std::thread reader([&] {
        std::uint64_t hits = 0;
        while (!stop.load(std::memory_order_acquire)) {
            for (std::uint64_t p = 0; p < 64; ++p) {
                const Manager::CpuWriteCheck check =
                    cm.CheckDeviceCpuWrite(mem, 0x100000 + p * 0x1000, 64, true, true, false);
                hits += check.has_exact_gpu_data ? 1 : 0;
            }
        }
        (void)hits;
    });

    writer.join();
    reader.join();
}

void TestWaveR2BufferRangeRetirement() {
    Coherence::Manager cm(false);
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

    // DMA replacement regression: replacing the only dirty range on a page via deferred subtract
    // + add + sync must NEVER expose the destination page as clean between subtract and add.
    cm.SubtractBufferGpuModifiedRangeDeferred(0x40000, 4096);
    assert(cm.AnyGpuModifiedDevicePages(0x40000, 4096));
    cm.AddBufferGpuModifiedRange(0x40200, 128);
    cm.SyncBufferGpuModifiedDevicePages(0x40000, 4096);
    assert(cm.AnyGpuModifiedDevicePages(0x40000, 4096));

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

    // Deferred subtract keeps lock-free device-page bitmap set until explicit Sync.
    cm.CancelBufferPendingGpuRanges(0x40200, 128);
    assert(!cm.HasUncommittedBufferFlushes());
    cm.SubtractBufferGpuModifiedRangeDeferred(0x40200, 128);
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
    Coherence::Manager cm(false);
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

void TestAsyncWorkLifecycleStates() {
    AsyncWorkLifecycle lifecycle;

    // 1. Recorded -> Cancelled before submit: no false completion, safe retirement, waiter released.
    const std::uint64_t id_cancel = lifecycle.Record(100, 1);
    assert(lifecycle.Find(id_cancel) != nullptr);
    assert(lifecycle.Find(id_cancel)->state == AsyncWorkState::Recorded);
    assert(!lifecycle.Retire(id_cancel)); // Cannot retire while Recorded.
    assert(!lifecycle.CanCommitReadback(id_cancel, 1, false, 100));
    assert(lifecycle.CancelBeforeSubmit(id_cancel));
    assert(lifecycle.Find(id_cancel)->state == AsyncWorkState::Cancelled);
    assert(lifecycle.Find(id_cancel)->waiters_released);
    assert(!lifecycle.Find(id_cancel)->completion_published);
    assert(!lifecycle.CanCommitReadback(id_cancel, 1, false, 100));
    assert(lifecycle.Retire(id_cancel));
    assert(lifecycle.Find(id_cancel)->state == AsyncWorkState::Retired);

    // 2. Recorded -> Submitted -> Completed: delayed readback allowed ONLY if dst_mapping_gen
    //    matches AND no newer CPU write happened (Contract §18).
    const std::uint64_t id_ok = lifecycle.Record(200, 5);
    const TimelinePoint sub_pt = TimelinePoint::Single(QueueId::Graphics, 42);
    assert(lifecycle.Submit(id_ok, sub_pt));
    assert(lifecycle.Find(id_ok)->state == AsyncWorkState::Submitted);
    assert(!lifecycle.Retire(id_ok));             // Cannot retire while Submitted.
    assert(!lifecycle.CancelBeforeSubmit(id_ok)); // Cannot cancel after submit.

    const TimelinePoint done_early = TimelinePoint::Single(QueueId::Graphics, 41);
    assert(lifecycle.PollCompletions(done_early).empty());
    assert(!lifecycle.CanCommitReadback(id_ok, 5, false, 200));

    const TimelinePoint done_ok = TimelinePoint::Single(QueueId::Graphics, 42);
    const std::vector<std::uint64_t> done_ids = lifecycle.PollCompletions(done_ok);
    assert(done_ids.size() == 1 && done_ids[0] == id_ok);
    assert(lifecycle.Find(id_ok)->state == AsyncWorkState::Completed);
    assert(lifecycle.Find(id_ok)->completion_published);
    // Exact match and no newer CPU write -> safe to commit readback.
    assert(lifecycle.CanCommitReadback(id_ok, 5, false, 200));
    // Newer CPU write -> MUST refuse delayed readback!
    assert(!lifecycle.CanCommitReadback(id_ok, 5, true, 200));
    // Remapped destination -> MUST refuse delayed readback!
    assert(!lifecycle.CanCommitReadback(id_ok, 6, false, 200));
    assert(!lifecycle.CanCommitReadback(id_ok, 0, false, 200));
    assert(!lifecycle.CanCommitReadback(id_ok, 5, false, 201));
    assert(lifecycle.Retire(id_ok));

    // 3. Recorded -> Submitted -> Failed (post-submit failure) & OnDeviceLoss().
    const std::uint64_t id_fail = lifecycle.Record(300, 7);
    const TimelinePoint fail_pt = TimelinePoint::Single(QueueId::Graphics, 99);
    assert(lifecycle.Submit(id_fail, fail_pt));
    assert(lifecycle.FailAfterSubmit(id_fail));
    assert(lifecycle.Find(id_fail)->state == AsyncWorkState::Failed);
    assert(lifecycle.Find(id_fail)->waiters_released);
    assert(!lifecycle.Find(id_fail)->completion_published);
    assert(!lifecycle.CanCommitReadback(id_fail, 7, false, 300));
    assert(!lifecycle.Retire(id_fail));
    assert(lifecycle.PollCompletions(fail_pt).empty());
    assert(lifecycle.Retire(id_fail));

    // 4. Device loss transitions in-flight Submitted -> Failed and Recorded -> Cancelled.
    const std::uint64_t id_dl_rec = lifecycle.Record(400, 9);
    const std::uint64_t id_dl_sub = lifecycle.Record(400, 9);
    const TimelinePoint dl_pt = TimelinePoint::Single(QueueId::Graphics, 120);
    assert(lifecycle.Submit(id_dl_sub, dl_pt));
    assert(lifecycle.OnDeviceLoss() == 2);
    assert(lifecycle.Find(id_dl_rec)->state == AsyncWorkState::Cancelled);
    assert(lifecycle.Find(id_dl_sub)->state == AsyncWorkState::Failed);
    assert(!lifecycle.CanCommitReadback(id_dl_rec, 9, false, 400));
    assert(!lifecycle.CanCommitReadback(id_dl_sub, 9, false, 400));
    assert(lifecycle.Retire(id_dl_rec));
    assert(lifecycle.Retire(id_dl_sub));
}

} // namespace

int main() {
    TestTimelineLifetime();
    TestFallbackRingWithoutManager();
    TestCoherenceVerifyAndAliases();
    TestPartialWrites();
    TestConcurrentCoherenceStress();
    TestWaveR2BufferRangeRetirement();
    TestWaveR5QueryPageTracking();
    TestAsyncWorkLifecycleStates();
    std::printf("ALL G1 LIFETIME AND COHERENCE TESTS PASSED\n");
    return 0;
}
