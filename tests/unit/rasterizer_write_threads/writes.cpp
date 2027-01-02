// SPDX-FileCopyrightText: Copyright 2026 NXEmu Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// CPU writes to GPU-cached memory are reported from guest cores and from host threads that are
// not guest cores: HLE services write guest memory, and the GPU thread reports the CPU writes it
// harvests before a fence. A write can wait for the GPU thread inside the video module (an
// in-place read only it may submit, a download it must publish first), so the writer may hold no
// state the GPU thread's report needs. The production definitions from nxemu-os/core/memory.cpp
// (extracted unchanged by extract.py) run over a video module whose waits stand in for those,
// with the production GPU dirty memory manager.

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <span>
#include <thread>
#include <tuple>
#include <vector>

#include "nxemu-module-spec/operating_system.h"
#include "nxemu-module-spec/video.h"

#include "nxemu-os/core/gpu_dirty_memory_manager.h"
#include "nxemu-os/core/hardware_properties.h"

namespace {
constexpr uint64_t PAGE_SIZE = 0x1000;
constexpr uint64_t PAGES = 16;

// Like KernelCore: guest cores are 0-3, and every other host thread has the same ID
constexpr size_t OTHER_HOST_THREAD = UINT8_MAX;
thread_local size_t host_thread_id = OTHER_HOST_THREAD;

// Where the video module waits for the GPU thread, for the calling thread
thread_local std::function<void()> wait_for_gpu;

constexpr std::chrono::seconds WAIT_LIMIT{5};

class Event {
public:
    void Set() {
        {
            std::scoped_lock lock{mutex};
            set = true;
        }
        cv.notify_all();
    }

    bool Wait() {
        std::unique_lock lock{mutex};
        return cv.wait_for(lock, WAIT_LIMIT, [this] { return set; });
    }

private:
    std::mutex mutex;
    std::condition_variable cv;
    bool set{};
};

// Like VideoManager: a write waits first, then asks the caches about its page unless it is the
// last page the writer reported
struct FakeVideo {
    const uint8_t* base{};
    uint32_t cache_queries{};

    uint64_t Address(const uint8_t* pointer) const {
        return static_cast<uint64_t>(pointer - base);
    }

    static void WaitForGpu() {
        if (wait_for_gpu) {
            wait_for_gpu();
        }
    }

    void HandleRasterizerWrite(const uint8_t* pointer, uint64_t size, uint64_t* last_page,
                               RasterizerDirtyCollect collect, void* user_data,
                               [[maybe_unused]] bool wait_protected_downloads = true) {
        WaitForGpu();
        const uint64_t address = Address(pointer);
        if (*last_page != address / PAGE_SIZE) {
            ++cache_queries;
            *last_page = address / PAGE_SIZE;
        }
        collect(address, size, user_data);
    }

    void HandleRasterizerCoarseWrite(const uint8_t* pointer, uint64_t size,
                                     RasterizerDirtyCollect collect, void* user_data) {
        collect(Address(pointer), size, user_data);
    }

    void InvalidateMemory([[maybe_unused]] const uint8_t* pointer, [[maybe_unused]] uint64_t size) {
        WaitForGpu();
    }

    uint64_t InvalidateNceMemory([[maybe_unused]] const uint8_t* pointer, uint64_t size,
                                 [[maybe_unused]] uint64_t max_coalesce_size) {
        WaitForGpu();
        return size;
    }
};

struct FakeSystem {
    FakeVideo video;

    FakeVideo& GetVideo() {
        return video;
    }

    size_t GetCurrentHostThreadID() const {
        return host_thread_id;
    }
};

struct Impl {
    FakeSystem& system;
    uint8_t* memory;
    const uint64_t rasterizer_readback_generation;

    template <typename OnUnmapped, typename OnRasterizer>
    uint8_t* GetPointerImpl(uint64_t vaddr, OnUnmapped&&, OnRasterizer&&) {
        return memory + vaddr;
    }

#include "impl.inc"

    std::array<GPUDirtyState, Hardware::MaxCoreCount> rasterizer_write_areas{};
    std::span<Core::GPUDirtyMemoryManager> gpu_dirty_managers;
};

using WriteReport = Impl::WriteReport;

struct Invalidation {
    uint64_t address;
    uint64_t size;
    bool coarse;

    bool operator==(const Invalidation&) const = default;
};

struct Recorder : ICacheInvalidator {
    std::vector<Invalidation> invalidations;

    void OnCacheInvalidation(uint64_t address, uint32_t size) override {
        invalidations.push_back({address, size, false});
    }

    void OnCoarseCacheInvalidation(uint64_t address, uint32_t size) override {
        invalidations.push_back({address, size, true});
    }
};

struct Fixture {
    explicit Fixture(uint64_t generation = 1) : impl{system, memory.data(), generation} {
        system.video.base = memory.data();
        impl.gpu_dirty_managers = managers;
    }

    std::vector<Invalidation> Gather(size_t core) {
        Recorder recorder;
        managers[core].Gather(&recorder);
        return recorder.invalidations;
    }

    std::vector<uint8_t> memory = std::vector<uint8_t>(PAGES * PAGE_SIZE);
    FakeSystem system;
    std::array<Core::GPUDirtyMemoryManager, Hardware::MaxCoreCount> managers;
    Impl impl;
};

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", what);
    }
}

constexpr uint64_t WRITTEN = 2 * PAGE_SIZE + 0x40;
constexpr uint64_t HARVESTED = 5 * PAGE_SIZE;

// Host thread `writer` reports a CPU write that waits in the video module until the GPU thread
// reported a page it harvested, as RasterizerVulkan::RequestInPlaceSubmit waits for the GPU
// thread to submit. The GPU thread may not have to wait for the writer.
void HarvestDuringWrite(const char* what, size_t writer, bool collects,
                        const std::function<void(Impl&)>& write) {
    Fixture f;
    Event writer_waits;
    Event harvested;
    bool harvest_done = false;
    std::thread writer_thread([&] {
        host_thread_id = writer;
        wait_for_gpu = [&] {
            writer_waits.Set();
            harvest_done = harvested.Wait();
        };
        write(f.impl);
    });
    std::thread gpu_thread([&] {
        if (!writer_waits.Wait()) {
            return;
        }
        f.impl.HandleRasterizerWrite(HARVESTED, PAGE_SIZE, WriteReport::Coarse);
        harvested.Set();
    });
    writer_thread.join();
    gpu_thread.join();
    if (!harvest_done) {
        ++failures;
        std::fprintf(stderr, "FAIL %s: the GPU thread's harvest waited for the writer\n", what);
        return;
    }
    // The GPU thread collects with the last core, and so does the writer
    std::vector<Invalidation> expected{{HARVESTED, PAGE_SIZE, true}};
    if (collects) {
        expected.insert(expected.begin(), {WRITTEN, 4, false});
    }
    if (f.Gather(Hardware::EmulatedCoreCount() - 1) != expected) {
        ++failures;
        std::fprintf(stderr, "FAIL %s: the last core's dirty memory lost a write\n", what);
    }
}

void HarvestDuringWrites() {
    HarvestDuringWrite("write on core 3", 3, true,
                       [](Impl& impl) { impl.HandleRasterizerWrite(WRITTEN, 4); });
    HarvestDuringWrite("write from an HLE service thread", OTHER_HOST_THREAD, true,
                       [](Impl& impl) { impl.HandleRasterizerWrite(WRITTEN, 4); });
    HarvestDuringWrite("NCE write fault on core 3", 3, false,
                       [](Impl& impl) { impl.InvalidateGPUMemory(impl.memory + WRITTEN, 4); });
    HarvestDuringWrite("coalesced NCE write fault on core 3", 3, false, [](Impl& impl) {
        std::ignore = impl.InvalidateNceGPUMemory(impl.memory + WRITTEN, 4, PAGE_SIZE);
    });
}

// The cache queries of one write, from a new host thread with the given ID
uint32_t CacheQueries(Fixture& f, size_t host_thread, uint64_t address) {
    const uint32_t before = f.system.video.cache_queries;
    std::thread([&] {
        host_thread_id = host_thread;
        f.impl.HandleRasterizerWrite(address, 4);
    }).join();
    return f.system.video.cache_queries - before;
}

// A writer asks the caches again only about a page that is not the last one it wrote itself
void LastWrittenPages() {
    Fixture f;
    Check(CacheQueries(f, 3, WRITTEN) == 1, "core 3's first write asks the caches");
    Check(CacheQueries(f, OTHER_HOST_THREAD, HARVESTED) == 1,
          "a service thread's first write asks the caches");
    Check(CacheQueries(f, 3, WRITTEN + 8) == 0,
          "another thread's write does not change the last page of core 3");
    Check(CacheQueries(f, OTHER_HOST_THREAD, HARVESTED + 8) == 1,
          "a new service thread has no last page");
    Check(CacheQueries(f, 0, WRITTEN) == 1, "core 0 keeps its own last page");
    Check(f.Gather(0) == std::vector<Invalidation>{{WRITTEN, 4, false}},
          "core 0 collects in its own dirty memory");
    Check(f.Gather(3) == std::vector<Invalidation>{{WRITTEN, 4, false},
                                                   {HARVESTED, 4, false},
                                                   {WRITTEN + 8, 4, false},
                                                   {HARVESTED + 8, 4, false}},
          "core 3 and the other threads collect in the last core's dirty memory");

    // The memory of the next session knows nothing of the last page of this thread
    f.impl.HandleRasterizerWrite(HARVESTED, 4);
    Fixture next{2};
    next.impl.HandleRasterizerWrite(HARVESTED, 4);
    Check(next.system.video.cache_queries == 1, "a new memory generation forgets the last page");
}
} // namespace

int main() {
    HarvestDuringWrites();
    LastWrittenPages();
    std::fprintf(stderr, "%d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
