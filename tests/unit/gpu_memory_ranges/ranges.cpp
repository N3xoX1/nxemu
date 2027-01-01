// SPDX-License-Identifier: GPL-2.0-or-later
#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string_view>

VideoSettings videoSettings{};

namespace {
using VideoCommon::CacheType;
constexpr size_t Page = 4096;
constexpr size_t Big = 65536;
constexpr GPUVAddr Base = 0x8000000;

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

struct Observer : TestRasterizer {
    std::vector<std::pair<DAddr, uint64_t>> ranges;
    DAddr dirty_byte{};
    void FlushRegion(DAddr addr, uint64_t size, CacheType which) override {
        Check(which == CacheType::QueryCache, "wrong flush mask");
        if (!ranges.empty() && ranges.back().first + ranges.back().second == addr) {
            ranges.back().second += size;
        } else {
            ranges.emplace_back(addr, size);
        }
    }
    bool MustFlushRegion(DAddr addr, uint64_t size, CacheType which) override {
        Check(which == CacheType::QueryCache, "wrong dirty mask");
        return addr <= dirty_byte && dirty_byte - addr < size;
    }
};

void CheckPages(CopyFixture& f) {
    Observer observer;
    Tegra::MemoryManager& gpu = f.gpu;
    gpu.BindRasterizer(&observer);
    constexpr size_t length = 8 * Big;
    gpu.Map(Base, f.Source, length);
    observer.dirty_byte = f.Source + 3 * Big;
    for (int pass = 0; pass < 2; ++pass) {
        observer.ranges.clear();
        gpu.FlushRegion(Base + 7, length - 10, CacheType::QueryCache);
        Check(observer.ranges.size() == 1 && observer.ranges.front().first == f.Source + 7 &&
              observer.ranges.front().second == length - 10, "linear flush bounds");
        Check(gpu.IsMemoryDirty(Base, length, CacheType::QueryCache), "dirty linear mapping");
        Check(gpu.GetSubmappedDeviceRange(Base, length).size() == 1, "linear device range");
    }
    gpu.Unmap(Base + 3 * Big, Page);
    Check(!gpu.IsMemoryDirty(Base, length, CacheType::QueryCache), "stale dirty after unmap");
    Check(gpu.GetSubmappedDeviceRange(Base, length).size() == 2, "stale range after unmap");
    gpu.Map(Base + 3 * Big, f.Destination, Page, Tegra::PTEKind::INVALID, false);
    Check(gpu.GetSubmappedDeviceRange(Base, length).size() == 3, "stale range after remap");
    observer.dirty_byte = f.Destination;
    Check(gpu.IsMemoryDirty(Base, length, CacheType::QueryCache), "missed remapped page");
    std::mt19937 rng{0x7632};
    for (unsigned iteration = 0; iteration < 400; ++iteration) {
        const bool big = rng() % 3 == 0;
        const size_t unit = big ? Big : Page;
        const GPUVAddr address = Base + (rng() % (128 * Big / unit)) * unit;
        const size_t bytes = (1 + rng() % 16) * unit;
        switch (rng() % 4) {
        case 0:
            gpu.Unmap(address, bytes);
            break;
        case 1:
            gpu.MapSparse(address, bytes, big);
            break;
        default:
            gpu.Map(address, f.Source + (rng() % 64) * Big, bytes, Tegra::PTEKind::INVALID, big);
        }
        const GPUVAddr start = Base + rng() % (128 * Big);
        const size_t size = 1 + rng() % (32 * Big);
        const GPUVAddr end = start + size;
        std::optional<DAddr> first;
        std::vector<std::pair<DAddr, uint64_t>> expected;
        for (GPUVAddr page = start & ~(Page - 1); page < end; page += Page) {
            const std::optional<DAddr> mapped = gpu.GpuToCpuAddress(page);
            if (!mapped) continue;
            if (!first) first = mapped;
            const GPUVAddr lo = std::max(page, start);
            const DAddr device = *mapped + (lo - page);
            const uint64_t length = std::min(page + Page, end) - lo;
            if (!expected.empty() && expected.back().first + expected.back().second == device) {
                expected.back().second += length;
            } else {
                expected.emplace_back(device, length);
            }
        }
        Check(first == gpu.GpuToCpuAddress(start, size), "first mapped page mismatch");
        observer.ranges.clear();
        gpu.FlushRegion(start, size, CacheType::QueryCache);
        Check(observer.ranges == expected, "flush range mismatch after remap");
        observer.dirty_byte = f.Source + rng() % (80 * Big);
        const bool dirty = std::any_of(expected.begin(), expected.end(), [&](const auto& range) {
            return observer.dirty_byte >= range.first && observer.dirty_byte - range.first < range.second;
        });
        Check(gpu.IsMemoryDirty(start, size, CacheType::QueryCache) == dirty, "dirty range mismatch");
    }
    gpu.BindRasterizer(&f.rasterizer);
    const GPUVAddr limit = 1ULL << 32;
    gpu.Map(limit - Page, f.Source, Page, Tegra::PTEKind::INVALID, false);
    Check(!gpu.GpuToCpuAddress(limit - 2 * Page, Page), "read past exclusive end");
    Check(gpu.GpuToCpuAddress(limit - 2 * Page, Page + 1) == f.Source, "missing final page");
    Check(!gpu.GpuToCpuAddress(limit, 1), "past address space");
    Check(!gpu.GpuToCpuAddress(f.Source, 0), "empty aligned lookup");
    Check(!gpu.GpuToCpuAddress(f.Source + 11, 0), "empty unaligned lookup");
    Check(gpu.GpuToCpuAddress(f.Source + 11, 1) == f.Source, "unaligned nonempty lookup");
}

void CheckFilter() {
    VideoCommon::FlushRegionCacheFilter<24> filter;
    const CacheType type = CacheType::TextureCache;
    filter.Register(63 * Big, Big, type);
    filter.Register(129 * Big, Big, CacheType::BufferCache);
    for (uint64_t lo = 0; lo < 256; ++lo) {
        for (uint64_t hi = lo; hi < 256; ++hi) {
            const CacheType expected = (lo <= 63 && hi >= 63 ? type : CacheType::None) |
                                  (lo <= 129 && hi >= 129 ? CacheType::BufferCache : CacheType::None);
            const uint64_t start = lo * Big + 7;
            Check(filter.Filter(start, (hi + 1) * Big - start, CacheType::All) == expected,
                  "cache filter word boundary");
        }
    }
    filter.Register(1ULL << 24, 1, type);
    Check(filter.Filter(0, 1, CacheType::All) == type, "unbounded registration");
    Check(filter.Filter(0, 131 * Big, CacheType::All) == (type | CacheType::BufferCache),
          "unbounded registration over multiple words");
    Check(filter.Filter(0, 131 * Big, CacheType::QueryCache) == CacheType::None, "requested subset");
}

// The size of an allocation is remembered between two mapping changes
void CheckLayoutSizes(CopyFixture& f) {
    constexpr size_t Pages = 48 * Big / Page;
    Tegra::MemoryManager other{f.device, 32, 1ULL << 32};
    struct Space {
        Tegra::MemoryManager& gpu;
        std::array<Tegra::PTEKind, Pages> kinds;
    };
    std::array<Space, 2> spaces{Space{f.gpu, {}}, Space{other, {}}};
    for (Space& space : spaces) {
        space.gpu.BindRasterizer(&f.rasterizer);
        space.gpu.Unmap(Base, (Pages + 1) * Page);
        space.kinds.fill(Tegra::PTEKind::INVALID);
    }
    std::mt19937 rng{0x5123};
    for (unsigned iteration = 0; iteration < 2000; ++iteration) {
        // Both generations stay close, and equal half of the time
        const bool second = spaces[1].gpu.MappingGeneration() < spaces[0].gpu.MappingGeneration();
        Space& changed = spaces[second ? 1 : rng() % spaces.size()];
        const size_t first = rng() % Pages;
        const size_t count = 1 + rng() % std::min<size_t>(Pages - first, 64);
        const bool unmap = rng() % 3 == 0;
        const Tegra::PTEKind kind = unmap ? Tegra::PTEKind::INVALID
                                          : rng() % 2 ? Tegra::PTEKind::PITCH : Tegra::PTEKind::Z16;
        if (unmap) {
            changed.gpu.Unmap(Base + first * Page, count * Page);
        } else {
            changed.gpu.Map(Base + first * Page, f.Source, count * Page, kind, false);
        }
        std::fill_n(changed.kinds.begin() + first, count, kind);
        // Several lookups in a row in each address space, the last one often being the next to
        // change
        const size_t order = rng() % 2;
        for (unsigned lookup = 0; lookup < 24; ++lookup) {
            const Space& space = spaces[(lookup / 6 + order) % 2];
            const size_t page = lookup < 12 ? (first + lookup / 4) % Pages : rng() % Pages;
            const size_t offset = lookup % 3 ? rng() % Page : 0;
            size_t end = page;
            while (end < Pages && space.kinds[page] != Tegra::PTEKind::INVALID &&
                   space.kinds[end] == space.kinds[page]) {
                ++end;
            }
            const size_t expected = end == page ? 0 : (end - page) * Page - offset;
            const GPUVAddr address = Base + page * Page + offset;
            Check(space.gpu.GetMemoryLayoutSize(address) == expected, "allocation size");
            Check(space.gpu.GetMemoryLayoutSize(address) == expected, "remembered allocation size");
        }
    }
}

template <typename F>
void Measure(const char* label, int repetitions, F operation) {
    std::array<double, 9> samples{};
    uint64_t sum = 0;
    for (double& sample : samples) {
        const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
        for (int i = 0; i < repetitions; ++i) {
            sum += operation(i);
        }
        sample = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin)
                     .count() / repetitions;
    }
    std::sort(samples.begin(), samples.end());
    std::printf("%-26s %10.2f ns  %llu\n", label, samples[4], static_cast<unsigned long long>(sum));
}

void Benchmark(CopyFixture& f) {
    Tegra::MemoryManager& gpu = f.gpu;
    constexpr uint64_t size = 8 * 1024 * 1024;
    gpu.MapSparse(Base, size);
    gpu.Map(Base + size - Page, f.Source, Page, Tegra::PTEKind::INVALID, false);
    Measure("first mapped 8 MiB", 4000, [&](unsigned i) {
        return gpu.GpuToCpuAddress(Base + i % Page, size - Page + 1).value_or(0);
    });
    Measure("first mapped 64 B", 500000, [&](unsigned i) {
        return gpu.GpuToCpuAddress(f.Source + (i % 1024) * 64, 64).value_or(0);
    });
    Measure("filter empty 64 B", 500000, [&](unsigned i) {
        return static_cast<uint32_t>(f.device.FilterFlushCaches(f.Source + i % Page, 64, CacheType::All));
    });
    Measure("filter empty 8 MiB", 20000, [&](unsigned i) {
        return static_cast<uint32_t>(f.device.FilterFlushCaches(f.Source + i % Page, size, CacheType::All));
    });
    Measure("dirty 64 B", 500000, [&](unsigned i) {
        return gpu.IsMemoryDirty(f.Source + i % Page, 64);
    });
    Measure("dirty 8 MiB", 20000, [&](unsigned) { return gpu.IsMemoryDirty(f.Source, size); });
    Measure("flush 8 MiB", 20000, [&](unsigned) {
        gpu.FlushRegion(f.Source, size);
        return f.rasterizer.flushes;
    });
    Measure("device ranges 8 MiB", 15000, [&](unsigned) {
        return gpu.GetSubmappedDeviceRange(f.Source, size).size();
    });
    Measure("remap 8 MiB", 300, [&](unsigned i) {
        return gpu.Map(Base, i % 2 ? f.Source : f.Destination, size);
    });
}
} // namespace

int main(int argc, char** argv) {
    CopyFixture f;
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        Benchmark(f);
    } else {
        CheckFilter();
        CheckPages(f);
        CheckLayoutSizes(f);
    }
}
