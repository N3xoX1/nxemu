// SPDX-License-Identifier: GPL-2.0-or-later
#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include "common/range_sets.inc"
#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_video_core/buffer_cache/gpu_modified_ranges.h"
#include <chrono>
#include <cstdio>
#include <future>
#include <latch>
#include <map>
#include <stdexcept>

VideoSettings videoSettings{};

namespace {

constexpr uint64_t Page = Core::DEVICE_PAGESIZE;
constexpr DAddr Base = 0x100000;
constexpr DAddr CpuBase = 0x10000;

unsigned checks{};

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

// The page state the OS side applies: cached pages report CPU writes, write protected
// pages report them exactly
struct RecordingMemory : TestMemory {
    std::map<uint64_t, int32_t> cached;
    std::map<uint64_t, int32_t> write_protected;
    void UpdateGuestPageWatch(uint64_t vaddr, uint64_t size, GuestPageWatch watch, int32_t delta) override {
        if (watch == GuestPageWatch::ReadCached) {
            return;
        }
        std::map<uint64_t, int32_t>& counts = watch == GuestPageWatch::Cached ? cached : write_protected;
        for (uint64_t page = vaddr / Page; page < (vaddr + size) / Page; ++page) {
            counts[page] += delta;
        }
    }
};

struct Fixture {
    RecordingMemory memory;
    TestRasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{memory};
    Core::Asid asid;
    VideoCommon::GpuModifiedRanges<DAddr, Page> ranges;

    Fixture() : asid(device.RegisterProcess(&memory)) {
        device.BindInterface(&rasterizer);
        device.Map(Base, CpuBase, Page, asid, true);
        ranges.SetOnPages([this](DAddr addr, uint64_t size, int32_t delta) {
            device.UpdatePagesGpuModifiedCount(addr, size, delta);
        });
    }

    bool Cached() {
        return memory.cached[CpuBase / Page] > 0;
    }
    int32_t WriteProtected() {
        return memory.write_protected[CpuBase / Page];
    }
};

// The GPU owns bytes at the end of a page, and the CPU writes its start: the buffer tracker
// untracks the page. A second CPU write, into the GPU-owned bytes, must still be reported.
void TestCpuWriteNextToGpuBytes() {
    Fixture f;
    f.device.UpdatePagesCachedCount(Base, Page, 1);
    f.ranges.Add(Base + 0xf00, 0x100);
    Check(f.Cached() && f.WriteProtected() == 1, "a page with GPU-written bytes is write protected");

    f.device.UpdatePagesCachedCount(Base, Page, -1);
    Check(f.Cached(), "the page stays cached after the first CPU write untracks it");
    Check(f.WriteProtected() == 1, "the page stays write protected after the first CPU write");

    f.ranges.Subtract(Base + 0xf00, 0x100);
    Check(!f.Cached() && f.WriteProtected() == 0, "the last GPU-written range releases the page");
}

// A GPU write to a page the buffer tracker doesn't hold caches it until the range is released
void TestGpuWriteOnUntrackedPage() {
    Fixture f;
    f.ranges.Add(Base + 0x10, 0x20);
    Check(f.Cached() && f.WriteProtected() == 1, "GPU-written bytes cache an untracked page");
    f.device.UpdatePagesCachedCount(Base, Page, 1);
    f.ranges.Subtract(Base, Page);
    Check(f.Cached() && f.WriteProtected() == 0, "the buffer tracker keeps the page cached");
}

#if !defined(__APPLE__)
// A held page can outlive its backing: its late release must not reach the CPU page
void TestCachedWatchFollowsBacking() {
    constexpr DAddr OtherCpuBase = CpuBase + 4 * Page;
    Fixture f;
    f.device.UpdatePagesCachedCount(Base, Page, 1);
    Check(f.memory.cached[CpuBase / Page] == 1, "a cached device page watches its CPU page");
    f.device.Map(Base, OtherCpuBase, Page, f.asid, true);
    Check(f.memory.cached[CpuBase / Page] == 0 && f.memory.cached[OtherCpuBase / Page] == 1,
          "a remap moves the watch to the new CPU page");
    f.device.Unmap(Base, Page);
    Check(f.memory.cached[OtherCpuBase / Page] == 0, "an unmap releases the watch");
    f.device.UpdatePagesCachedCount(Base, Page, -1);
    Check(f.memory.cached[CpuBase / Page] == 0 && f.memory.cached[OtherCpuBase / Page] == 0,
          "the late release reaches no CPU page");
}
#endif

void TestRemapDuringReleaseBatch() {
    struct Memory : TestMemory {
        std::latch applying{1}, resume{1};
        std::map<DAddr, int> holds;
        void UpdateGuestPageWatch(DAddr addr, uint64_t, GuestPageWatch watch, int32_t delta) override {
            if (watch != GuestPageWatch::ReadCached) {
                return;
            }
            if (addr == CpuBase && delta < 0) {
                applying.count_down();
                resume.wait();
            }
            holds[addr] += delta;
        }
    } memory;
    struct Raster : TestRasterizer {
        std::latch unmapping{1};
        void WaitInPlaceReads(DAddr, uint64_t) override {
            if (watch_unmap) {
                watch_unmap = false;
                unmapping.count_down();
            }
        }
        bool watch_unmap{};
    } raster;
    Tegra::MaxwellDeviceMemoryManager device{memory};
    const auto asid = device.RegisterProcess(&memory);
    device.BindInterface(&raster);
    device.Map(Base, CpuBase, 2 * Page, asid, true);
    for (const auto addr : {Base, Base + Page}) {
        device.UpdatePagesReadCachedCount(addr, Page, 1);
        device.QueueReadCachedRelease(addr, Page);
    }
    auto apply = std::async(std::launch::async, [&] { device.ApplyQueuedReleases(); });
    memory.applying.wait();
    raster.watch_unmap = true;
    auto remap = std::async(std::launch::async, [&] {
        device.Unmap(Base + Page, Page);
        device.Map(Base + Page, CpuBase + 2 * Page, Page, asid, true);
    });
    raster.unmapping.wait();
    const auto remap_status = remap.wait_for(std::chrono::milliseconds{50});
    memory.resume.count_down();
    apply.get();
    remap.get();
    Check(remap_status == std::future_status::timeout, "remap waits for in-flight page releases");
    Check(memory.holds[CpuBase + Page] == 0 && memory.holds[CpuBase + 2 * Page] == 0,
          "the queued release reaches the original CPU mapping");
}

} // namespace

int main() {
    try {
        TestCpuWriteNextToGpuBytes();
        TestGpuWriteOnUntrackedPage();
#if !defined(__APPLE__)
        TestCachedWatchFollowsBacking();
#endif
        TestRemapDuringReleaseBatch();
    } catch (const std::exception& e) {
        std::printf("FAILED: %s\n", e.what());
        return 1;
    }
    std::printf("gpu_modified_protection: %u checks passed\n", checks);
    return 0;
}
