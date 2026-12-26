// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include <cstdint>
#include "nxemu-module-spec/operating_system.h"
#include "nxemu-os/core/gpu_dirty_memory_manager.h"
#include "nxemu-os/core/nce_written_ranges.h"

namespace {
constexpr uint64_t PageSize = 0x1000;
using Page = std::array<uint8_t, PageSize>;
using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;

Ranges Written(const Page& current, const Page& snapshot) {
    Ranges ranges;
    Core::ForEachNceWrittenRange(current.data(), snapshot.data(), PageSize,
                                 [&](uint64_t offset, uint64_t size) { ranges.emplace_back(offset, size); });
    return ranges;
}

void Store(Page& page, uint64_t offset, uint32_t value) {
    std::memcpy(page.data() + offset, &value, sizeof(value));
}

uint32_t Load(const Page& page, uint64_t offset) {
    uint32_t value;
    std::memcpy(&value, page.data() + offset, sizeof(value));
    return value;
}

// The buffer cache drops the GPU writes a CPU write overlaps and uploads guest memory there.
void Invalidate(Page& host, std::vector<bool>& gpu_modified, const Page& guest, const Ranges& ranges) {
    for (const auto& [offset, size] : ranges) {
        for (uint64_t i = offset; i < offset + size; ++i) {
            gpu_modified[i] = false;
            host[i] = guest[i];
        }
    }
}
// Invalidations the GPU thread applies when it gathers the CPU writes, relative to a page.
struct Recorder final : ICacheInvalidator {
    uint64_t base;
    Ranges ranges;
    Ranges coarse;
    explicit Recorder(uint64_t base_) : base{base_} {}
    void OnCacheInvalidation(uint64_t address, uint32_t size) override {
        ranges.emplace_back(address - base, size);
    }
    void OnCoarseCacheInvalidation(uint64_t address, uint32_t size) override {
        coarse.emplace_back(address - base, size);
    }
};

struct BlockingRecorder final : ICacheInvalidator {
    std::mutex mutex;
    std::condition_variable wake;
    bool entered{};
    bool release{};
    Ranges ranges;

    void OnCacheInvalidation(uint64_t address, uint32_t size) override {
        std::unique_lock lock(mutex);
        ranges.emplace_back(address, size);
        entered = true;
        wake.notify_all();
        wake.wait(lock, [&] { return release; });
    }
    void OnCoarseCacheInvalidation(uint64_t address, uint32_t size) override {
        OnCacheInvalidation(address, size);
    }
};

template <typename Collect>
Ranges Gathered(uint64_t base, const Ranges& written, Collect&& collect) {
    Core::GPUDirtyMemoryManager manager;
    for (const auto& [offset, size] : written) collect(manager, base + offset, size);
    Recorder recorder{base};
    manager.Gather(&recorder);
    return recorder.ranges;
}
} // namespace

int main() {
    unsigned failures{};
    const auto check = [&](bool ok, const char* label) {
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label); }
    };

    Page snapshot{};
    check(Written(snapshot, snapshot).empty(), "an unchanged page reports nothing");

    Page current = snapshot;
    Store(current, 0x104, 1);
    Ranges ranges = Written(current, snapshot);
    check(ranges.size() == 1 && ranges[0] == std::pair<uint64_t, uint64_t>{0x104, 4}, "one word is reported as itself");

    current = snapshot;
    Store(current, 0x3c, 1);
    Store(current, 0x40, 2);
    Store(current, 0x7c, 3);
    ranges = Written(current, snapshot);
    check(ranges == Ranges{{0x3c, 8}, {0x7c, 4}}, "unchanged words split writes across adjacent blocks");

    current = snapshot;
    Store(current, 0x0, 1);
    Store(current, 0x200, 2);
    ranges = Written(current, snapshot);
    check(ranges.size() == 2 && ranges[0] == std::pair<uint64_t, uint64_t>{0, 4} && ranges[1] == std::pair<uint64_t, uint64_t>{0x200, 4},
          "separate writes are reported separately");

    current.fill(0xff);
    ranges = Written(current, snapshot);
    check(ranges.size() == 1 && ranges[0] == std::pair<uint64_t, uint64_t>{0, PageSize}, "a rewritten page is one range");

    // Pokemon Legends Z-A: the GPU writes counters at the end of one storage buffer, in a page
    // that the CPU also fills from 0xaa0 with the next buffer. The counters are not downloaded.
    Page guest{};
    Page host = guest;
    std::vector<bool> gpu_modified(PageSize);
    for (uint64_t offset = 0x6c; offset < 0xa80; offset += 0x100) {
        Store(host, offset, 0xf9);
        for (uint64_t i = offset; i < offset + 4; ++i) gpu_modified[i] = true;
    }
    const Page fault_snapshot = guest;
    for (uint64_t offset = 0xaa0; offset < PageSize; offset += 4) Store(guest, offset, 0x1234);
    for (uint64_t offset = 0xaa0; offset < PageSize; offset += 4) Store(host, offset, 0x1234);

    Page old_host = host;
    std::vector<bool> old_modified = gpu_modified;
    Invalidate(old_host, old_modified, guest, {{0, PageSize}});
    check(Load(old_host, 0x6c) == 0, "reporting the whole page loses the GPU counters (the bug)");

    Invalidate(host, gpu_modified, guest, Written(guest, fault_snapshot));
    bool kept = true;
    for (uint64_t offset = 0x6c; offset < 0xa80; offset += 0x100) kept &= Load(host, offset) == 0xf9 && gpu_modified[offset];
    check(kept, "the GPU counters next to a CPU write are kept");
    check(Load(host, 0xaa0) == 0x1234 && Load(host, PageSize - 4) == 0x1234, "the CPU write reaches the host buffer");

    // The GPU writes a counter at 0xaa8 and the CPU writes 4 bytes at 0xaa0, in the same 64-byte
    // block. The ranges reach the buffer cache through the GPU dirty memory manager.
    {
        constexpr uint64_t base = 0x19838000;
        Page guest{};
        Page host = guest;
        std::vector<bool> gpu_modified(PageSize);
        Store(host, 0xaa8, 0xf9);
        for (uint64_t i = 0xaa8; i < 0xaac; ++i) gpu_modified[i] = true;
        const Page before = guest;
        Store(guest, 0xaa0, 0x1234);
        Store(host, 0xaa0, 0x1234);
        const Ranges cpu = Written(guest, before);
        check(cpu.size() == 1 && cpu[0] == std::pair<uint64_t, uint64_t>{0xaa0, 4}, "the CPU write is one word");

        Page block_host = host;
        std::vector<bool> block_modified = gpu_modified;
        Invalidate(block_host, block_modified, guest,
                   Gathered(base, cpu, [](auto& m, uint64_t a, uint64_t n) { m.Collect(a, n); }));
        check(Load(block_host, 0xaa8) == 0, "64-byte collection loses the GPU counter (the bug)");

        const Ranges exact = Gathered(base, cpu, [](auto& m, uint64_t a, uint64_t n) { m.CollectExact(a, n); });
        check(exact == cpu, "exact collection invalidates only the CPU write");
        Invalidate(host, gpu_modified, guest, exact);
        check(Load(host, 0xaa8) == 0xf9 && gpu_modified[0xaa8], "the GPU counter in the same block is kept");
        check(Load(host, 0xaa0) == 0x1234, "the CPU write in the same block reaches the host buffer");
    }

    // CPU writes on both sides of an undownloaded GPU counter must not erase it.
    // Exercise holes inside one scan block and across adjacent scan blocks.
    for (const std::array<uint64_t, 3>& offsets : {std::array<uint64_t, 3>{0x100, 0x104, 0x108},
                               std::array<uint64_t, 3>{0x13c, 0x140, 0x144}}) {
        constexpr uint64_t base = 0x19838000;
        Page guest{};
        Page host{};
        std::vector<bool> gpu_modified(PageSize);
        const Page before = guest;
        Store(host, offsets[1], 0xf9);
        for (uint64_t i = offsets[1]; i < offsets[1] + 4; ++i) gpu_modified[i] = true;
        Store(guest, offsets[0], 1);
        Store(guest, offsets[2], 2);
        const Ranges cpu = Written(guest, before);
        check(cpu == Ranges{{offsets[0], 4}, {offsets[2], 4}},
              "unchanged words between CPU stores are not invalidated");
        Invalidate(host, gpu_modified, guest,
                   Gathered(base, cpu, [](auto& m, uint64_t a, uint64_t n) { m.CollectExact(a, n); }));
        check(Load(host, offsets[1]) == 0xf9 && gpu_modified[offsets[1]],
              "the GPU counter between CPU stores is kept");
        check(Load(host, offsets[0]) == 1 && Load(host, offsets[2]) == 2,
              "both CPU stores reach the host buffer");
    }

    // Two collectors retiring different 2-KiB windows concurrently must not
    // replace each other's current window or discard a pending invalidation.
    {
        constexpr uint64_t base = 0x1a000000;
        auto split = Gathered(base, {{0x7fc, 8}},
                              [](auto& m, uint64_t address, uint64_t size) { m.Collect(address, size); });
        std::sort(split.begin(), split.end());
        check(split == Ranges{{0x7c0, 64}, {0x800, 64}},
              "collection crossing a 2-KiB window preserves both halves");
    }

    // Concurrent collectors must retire the exact observed window atomically.
    {
        constexpr uint64_t base = 0x1a000000;
        constexpr uint64_t window_size = 0x800;
        constexpr size_t rounds = 512;
        {
            Core::GPUDirtyMemoryManager serial;
            for (size_t i = 0; i < rounds * 2; ++i) {
                serial.Collect(base + i * window_size, 4);
            }
            Recorder s{base};
            serial.Gather(&s);
            check(s.ranges.size() == rounds * 2, "serial collectors retain all windows");
        }
        Core::GPUDirtyMemoryManager manager;
        std::barrier ready{2};
        const auto collect = [&](uint64_t parity) {
            for (size_t i = 0; i < rounds; ++i) {
                ready.arrive_and_wait();
                manager.Collect(base + (2 * i + parity) * window_size, 4);
            }
        };
        std::thread one{collect, 0};
        std::thread two{collect, 1};
        one.join();
        two.join();

        Recorder recorder{base};
        manager.Gather(&recorder);
        std::sort(recorder.ranges.begin(), recorder.ranges.end());
        bool all_ranges = recorder.ranges.size() == rounds * 2;
        if (all_ranges) {
            for (size_t i = 0; i < recorder.ranges.size(); ++i) {
                all_ranges &= recorder.ranges[i] ==
                              std::pair<uint64_t, uint64_t>{i * window_size, 64};
            }
        }
        check(all_ranges, "concurrent collectors preserve every changed window");
    }

    // A page the JIT marked is reported whole, as a coarse write the caches keep GPU data under
    {
        Core::GPUDirtyMemoryManager manager;
        Recorder recorder{0};
        manager.CollectCoarse(0x5000, PageSize);
        manager.CollectExact(0x6000, 4);
        manager.Gather(&recorder);
        check(recorder.coarse == Ranges{{0x5000, PageSize}}, "a coarse write is gathered as coarse");
        check(recorder.ranges == Ranges{{0x6000, 4}}, "an exact write stays exact next to a coarse one");
    }

    // Exact writes that touch or overlap the previous one merge into it, and nothing else does
    {
        Core::GPUDirtyMemoryManager manager;
        Recorder recorder{0};
        manager.CollectExact(0x7000, 4);
        manager.CollectExact(0x7004, 4);
        manager.CollectExact(0x7002, 2);
        manager.CollectExact(0x7006, 8);
        manager.CollectExact(0x7020, 4);
        manager.CollectExact(0x701c, 4);
        manager.Gather(&recorder);
        check(recorder.ranges == Ranges{{0x7000, 14}, {0x7020, 4}, {0x701c, 4}},
              "exact writes merge only with the write before when they touch it");
    }

    // A readback gather can run while the GPU's invalidation callback is still
    // processing the preceding batch. The second gather must not reuse either
    // front buffer until the first has finished invoking its callbacks.
    {
        Core::GPUDirtyMemoryManager manager;
        BlockingRecorder first;
        Recorder second{0};
        std::atomic<bool> second_finished{false};
        std::atomic<bool> second_started{false};
        manager.CollectExact(0x1000, 4);
        manager.Collect(0x3000, 4);

        std::thread first_thread([&] { manager.Gather(&first); });
        {
            std::unique_lock lock(first.mutex);
            first.wake.wait(lock, [&] { return first.entered; });
        }

        manager.CollectExact(0x2000, 8);
        manager.Collect(0x4000, 4);
        std::thread second_thread([&] {
            second_started.store(true, std::memory_order_release);
            second_started.notify_one();
            manager.Gather(&second);
            second_finished.store(true, std::memory_order_release);
        });
        second_started.wait(false, std::memory_order_acquire);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        check(!second_finished.load(std::memory_order_acquire),
              "concurrent gathers do not reuse a front buffer during its callback");

        {
            std::scoped_lock lock(first.mutex);
            first.release = true;
        }
        first.wake.notify_all();
        first_thread.join();
        second_thread.join();
        check(first.ranges == Ranges{{0x1000, 4}, {0x3000, 64}}, "first gather retains its exact range");
        check(second.ranges == Ranges{{0x2000, 8}, {0x4000, 64}}, "second gather retains its exact range");
    }

    {
        Core::GPUDirtyMemoryManager manager;
        Recorder recorder{0};
        manager.Collect((1ULL << 39) - 64, 4);
        manager.Gather(&recorder);
        check(recorder.ranges == Ranges{{(1ULL << 39) - 64, 64}}, "last valid window is retained");
        recorder.ranges.clear();
        manager.Collect(1ULL << 39, 4);
        manager.Gather(&recorder);
        check(recorder.ranges.empty(), "out-of-range window is not interpreted as valid");
        manager.Collect(static_cast<uint64_t>(~0U) << 11, 4);
        manager.Gather(&recorder);
        check(recorder.ranges.empty(), "all-ones window sentinel is invalid");
    }

    // Gather and both collection paths run together; each unique range must
    // survive in either a completed batch or the final drain.
    {
        Core::GPUDirtyMemoryManager manager;
        constexpr size_t count = 4000;
        std::atomic<bool> done{false};
        Recorder a{0}, b{0};
        std::thread first([&] { while (!done.load()) manager.Gather(&a); });
        std::thread second([&] { while (!done.load()) manager.Gather(&b); });
        std::thread coarse([&] {
            for (size_t i = 0; i < count; ++i) manager.Collect(0x20000000 + i * 0x800, 4);
        });
        std::thread exact([&] {
            for (size_t i = 0; i < count; ++i) manager.CollectExact(0x30000000 + i * 0x800, 4);
        });
        coarse.join(); exact.join(); done.store(true);
        first.join(); second.join();
        manager.Gather(&a);
        a.ranges.insert(a.ranges.end(), b.ranges.begin(), b.ranges.end());
        std::sort(a.ranges.begin(), a.ranges.end());
        bool complete = a.ranges.size() == count * 2;
        if (complete) for (size_t i = 0; i < count; ++i) {
            complete &= a.ranges[i] == std::pair<uint64_t,uint64_t>{0x20000000 + i * 0x800, 64};
            complete &= a.ranges[count+i] == std::pair<uint64_t,uint64_t>{0x30000000 + i * 0x800, 4};
        }
        check(complete, "collectors and gatherers preserve all coarse and exact writes");
        Recorder empty{0}; manager.Gather(&empty); manager.Gather(&empty);
        check(empty.ranges.empty(), "empty gathers do not replay completed writes");
    }

    // GPU readback merge must honor the same 4-byte aligned word ownership granularity
    // as ForEachNceWrittenRange: a single modified byte inside a word protects the entire
    // 4-byte word from being partially overwritten by a pending GPU download.
    {
        Page snapshot;
        snapshot.fill(0xff);
        Page guest = snapshot;
        // CPU stores 0xFFFFFF00 (bytes: 00 FF FF FF) into word 0 while words 1..7 stay untouched.
        guest[0] = 0x00;

        std::array<uint8_t, 32> gpu_download{};
        gpu_download.fill(0xaa);
        // Distinct pattern in word 1..7 so we can verify untouched words receive GPU bytes.
        for (size_t i = 4; i < gpu_download.size(); ++i) {
            gpu_download[i] = static_cast<uint8_t>(0xb0 + i);
        }

        Core::MergeNceReadbackWords(snapshot.data(), guest.data(), 0, gpu_download.data(),
                                    gpu_download.size());

        check(guest[0] == 0x00 && guest[1] == 0xff && guest[2] == 0xff && guest[3] == 0xff,
              "readback merge preserves the full 4-byte CPU-written word (no 00 AA AA AA tear)");
        check(snapshot[0] == 0xff && snapshot[1] == 0xff && snapshot[2] == 0xff && snapshot[3] == 0xff,
              "readback merge leaves snapshot of CPU-written word untouched");
        bool gpu_copied = true;
        for (size_t i = 4; i < gpu_download.size(); ++i) {
            gpu_copied &= (guest[i] == gpu_download[i]) && (snapshot[i] == gpu_download[i]);
        }
        check(gpu_copied, "untouched words take GPU download bytes in both guest RAM and snapshot");
        const Ranges ranges = Written(guest, snapshot);
        check(ranges == Ranges{{0, 4}},
              "subsequent flush reports only the intact CPU-written 4-byte word");
    }

    // Unaligned readback chunks (leading partial, trailing partial, and sub-word interior)
    // must still check the enclosing aligned 4-byte word before overwriting any bytes.
    {
        Page snapshot;
        snapshot.fill(0xff);
        Page guest = snapshot;
        // Word 0 ([0..3]) modified at byte 0; word 1 ([4..7]) untouched;
        // word 2 ([8..11]) modified at byte 11 (outside [2..10] readback end!).
        guest[0] = 0x11;
        guest[11] = 0x22;

        std::array<uint8_t, 8> gpu_download{};
        gpu_download.fill(0xaa);
        // Readback covers [2..10): leading bytes [2..3] of word 0, full word 1 [4..7],
        // and trailing bytes [8..9] of word 2.
        Core::MergeNceReadbackWords(snapshot.data(), guest.data(), 2, gpu_download.data(),
                                    gpu_download.size());

        check(guest[0] == 0x11 && guest[1] == 0xff && guest[2] == 0xff && guest[3] == 0xff,
              "leading unaligned readback does not clobber bytes of a CPU-written word");
        check(guest[4] == 0xaa && guest[5] == 0xaa && guest[6] == 0xaa && guest[7] == 0xaa &&
                  snapshot[4] == 0xaa && snapshot[7] == 0xaa,
              "untouched middle word between unaligned edges receives GPU bytes");
        check(guest[8] == 0xff && guest[9] == 0xff && guest[10] == 0xff && guest[11] == 0x22,
              "trailing unaligned readback does not clobber bytes of a CPU-written word");

        // Sub-word readback completely inside a single word [12..15]:
        // word 3 untouched -> [13..15) updated; word 4 modified at byte 16 -> [17..19) preserved.
        guest[16] = 0x33;
        const std::array<uint8_t, 2> tiny{0x55, 0x66};
        Core::MergeNceReadbackWords(snapshot.data(), guest.data(), 13, tiny.data(), tiny.size());
        Core::MergeNceReadbackWords(snapshot.data(), guest.data(), 17, tiny.data(), tiny.size());
        check(guest[12] == 0xff && guest[13] == 0x55 && guest[14] == 0x66 && guest[15] == 0xff,
              "sub-word readback updates only its span inside an untouched word");
        check(guest[16] == 0x33 && guest[17] == 0xff && guest[18] == 0xff && guest[19] == 0xff,
              "sub-word readback preserves a CPU-written word");
    }

    // Multi-snapshot merge preserves any 4-byte word differing from ANY snapshot
    // (e.g. page in both nce_written and nce_flushing, or aliased across VAs).
    {
        Page snap_a;
        Page snap_b;
        snap_a.fill(0xff);
        snap_b.fill(0xff);
        Page guest = snap_a;
        // Word 0 differs from both; word 1 differs only from snap_b; word 2..7 match both.
        guest[0] = 0x10;
        snap_b[7] = 0x20;

        std::array<uint8_t, 32> gpu_download{};
        gpu_download.fill(0x77);
        uint8_t* refs[2] = {snap_a.data(), snap_b.data()};
        Core::MergeNceReadbackWordsMulti(refs, 2, guest.data(), 0, gpu_download.data(),
                                         gpu_download.size());

        check(guest[0] == 0x10 && guest[1] == 0xff && guest[2] == 0xff && guest[3] == 0xff,
              "multi-snapshot merge keeps word modified in both snapshots");
        check(guest[4] == 0xff && guest[5] == 0xff && guest[6] == 0xff && guest[7] == 0xff &&
                  snap_a[4] == 0xff && snap_b[7] == 0x20,
              "multi-snapshot merge keeps word differing from any snapshot");
        bool rest_ok = true;
        for (size_t i = 8; i < gpu_download.size(); ++i) {
            rest_ok &= (guest[i] == 0x77) && (snap_a[i] == 0x77) && (snap_b[i] == 0x77);
        }
        check(rest_ok, "multi-snapshot merge writes untouched words to guest and all snapshots");
    }

    std::printf("NCE written ranges: %u failures\n", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
