// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/buffer_cache/overlap_placement.h"
#include "yuzu_video_core/buffer_cache/view_index.h"
#include "yuzu_video_core/memory_manager.h"

#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

VideoSettings videoSettings{};

namespace {

unsigned g_checks = 0;

void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

void TestOverlapUncoveredGaps() {
    using VideoCommon::ByteRange;
    using VideoCommon::ComputeOverlapUncoveredGaps;

    // 1. Empty covered list -> entire range is one gap.
    {
        const boost::container::small_vector<ByteRange, 16> gaps =
            ComputeOverlapUncoveredGaps(0x10000, 0x40000, {});
        Check(gaps.size() == 1, "empty covered should yield 1 gap");
        Check(gaps[0].offset == 0 && gaps[0].size == 0x40000, "empty covered full range");
    }

    // 2. Single full-cover overlap -> 0 gaps.
    {
        const std::array<std::pair<DAddr, DAddr>, 1> covered{{{0x10000, 0x50000}}};
        const boost::container::small_vector<ByteRange, 16> gaps =
            ComputeOverlapUncoveredGaps(0x10000, 0x40000, covered);
        Check(gaps.empty(), "full cover should yield 0 gaps");
    }

    // 3. Unsorted overlaps with left, middle, and right gaps.
    {
        const std::array<std::pair<DAddr, DAddr>, 2> covered{{
            {0x40000, 0x50000},
            {0x20000, 0x30000},
        }};
        const boost::container::small_vector<ByteRange, 16> gaps =
            ComputeOverlapUncoveredGaps(0x10000, 0x50000, covered);
        Check(gaps.size() == 3, "left+middle+right gaps expected");
        Check(gaps[0].offset == 0x00000 && gaps[0].size == 0x10000, "left gap");
        Check(gaps[1].offset == 0x20000 && gaps[1].size == 0x10000, "middle gap");
        Check(gaps[2].offset == 0x40000 && gaps[2].size == 0x10000, "right gap");
    }

    // 4. Touching & overlapping covered intervals leave no spurious zero-size gaps.
    {
        const std::array<std::pair<DAddr, DAddr>, 3> covered{{
            {0x10000, 0x30000},
            {0x20000, 0x40000},
            {0x40000, 0x50000},
        }};
        const boost::container::small_vector<ByteRange, 16> gaps =
            ComputeOverlapUncoveredGaps(0x10000, 0x40000, covered);
        Check(gaps.empty(), "touching/overlapping full cover should yield 0 gaps");
    }

    // 5. Out-of-bounds intervals are safely clamped/ignored.
    {
        const std::array<std::pair<DAddr, DAddr>, 3> covered{{
            {0x00000, 0x10000},
            {0x20000, 0x60000},
            {0x70000, 0x80000},
        }};
        const boost::container::small_vector<ByteRange, 16> gaps =
            ComputeOverlapUncoveredGaps(0x10000, 0x40000, covered);
        Check(gaps.size() == 1, "clamped cover should leave 1 left gap");
        Check(gaps[0].offset == 0 && gaps[0].size == 0x10000, "clamped left gap");
    }
}

void TestGpuToCpuAddressRemapAndBigPageSkip() {
    constexpr size_t Page = 4096;
    constexpr size_t BigPage = 65536;
    constexpr DAddr DevBase = 0x100000;

    TestMemory memory;
    TestRasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{memory};
    const Core::Asid asid = device.RegisterProcess(&memory);
    device.BindInterface(&rasterizer);
    device.Map(DevBase, 0, 128 * Page, asid, true);

    Tegra::MemoryManager gpu{device, 32, 1ULL << 32};
    gpu.BindRasterizer(&rasterizer);

    // Unmapped region: both single-arg and range-arg return nullopt (skipping 64 KiB big pages).
    Check(!gpu.GpuToCpuAddress(0x100000).has_value(), "unmapped single addr must miss");
    Check(!gpu.GpuToCpuAddress(0x100000, 16 * BigPage).has_value(),
          "unmapped multi-big-page range must miss");

    // Out-of-range and overflow-edge addresses safely return nullopt.
    Check(!gpu.GpuToCpuAddress(1ULL << 32).has_value(), "OOB single addr must miss");
    Check(!gpu.GpuToCpuAddress((1ULL << 32) - Page, BigPage * 4).has_value(),
          "clamped OOB range must miss without overflow");
    Check(!gpu.GpuToCpuAddress(0x100000, 0).has_value(), "zero-size range must miss");

    // Reserved sparse region: Free/Reserved big pages must miss.
    const uint64_t gen0 = gpu.MappingGeneration();
    gpu.MapSparse(0x200000, 4 * BigPage, true);
    Check(gpu.MappingGeneration() > gen0, "MapSparse must advance MappingGeneration");
    Check(!gpu.GpuToCpuAddress(0x200000).has_value(), "reserved big page must miss");
    Check(!gpu.GpuToCpuAddress(0x200000, 4 * BigPage).has_value(),
          "reserved range must miss");

    // Map a single 4 KiB small page inside a big page after 2 unmapped big pages.
    const uint64_t gen1 = gpu.MappingGeneration();
    gpu.Map(0x420000 + 3 * Page, DevBase + 5 * Page, Page, Tegra::PTEKind::INVALID, false);
    Check(gpu.MappingGeneration() > gen1, "small-page Map must advance MappingGeneration");
    Check(!gpu.GpuToCpuAddress(0x420000 + 2 * Page).has_value(),
          "unmapped small page before mapped small page must miss");
    const std::optional<DAddr> small_hit = gpu.GpuToCpuAddress(0x420000 + 3 * Page + 0x123);
    Check(small_hit.has_value() && *small_hit == DevBase + 5 * Page + 0x123,
          "mapped small page must translate with sub-page offset");
    const std::optional<DAddr> range_small_hit = gpu.GpuToCpuAddress(0x400000, 3 * BigPage);
    Check(range_small_hit.has_value() && *range_small_hit == DevBase + 5 * Page,
          "range scan skipping unmapped big pages must find small page");

    // Remap mapped -> mapped (small page -> different device address) must reflect new target.
    const uint64_t gen2 = gpu.MappingGeneration();
    gpu.Map(0x420000 + 3 * Page, DevBase + 9 * Page, Page, Tegra::PTEKind::INVALID, false);
    Check(gpu.MappingGeneration() > gen2, "remap must advance MappingGeneration");
    const std::optional<DAddr> remap_hit = gpu.GpuToCpuAddress(0x420000 + 3 * Page);
    Check(remap_hit.has_value() && *remap_hit == DevBase + 9 * Page,
          "mapped->mapped remap must return new device address");

    // Map a big page, then partially unmap its first 4 KiB and verify the second 4 KiB stays mapped.
    gpu.Map(0x500000, DevBase + 16 * Page, BigPage, Tegra::PTEKind::INVALID, true);
    const std::optional<DAddr> big_hit = gpu.GpuToCpuAddress(0x500000 + 0x40);
    Check(big_hit.has_value() && *big_hit == DevBase + 16 * Page + 0x40,
          "big page must translate");
    gpu.Unmap(0x500000, Page);
    Check(!gpu.GpuToCpuAddress(0x500000).has_value(), "unmapped head of big page must miss");
    const std::optional<DAddr> tail_hit = gpu.GpuToCpuAddress(0x500000, BigPage);
    Check(tail_hit.has_value() && *tail_hit == DevBase + 17 * Page,
          "remaining tail of partially unmapped big page must translate");
}

void TestViewIndex() {
    using VideoCommon::ViewIndex;
    struct View {
        uint32_t offset;
        uint32_t size;
        uint32_t format;
        bool operator==(const View&) const = default;
    };
    std::vector<View> views;
    ViewIndex index;
    // Few hash values, so that most searches have to walk over other views
    const auto hash = [](const View& view) {
        return ViewIndex::Hash(view.offset, view.size, view.format) & 7U;
    };
    const auto hash_of = [&](size_t position) { return hash(views[position]); };
    const auto find = [&](const View& view) {
        return index.Find(hash(view), [&](uint32_t position) { return views[position] == view; });
    };
    Check(find({0, 16, 1}) == ViewIndex::NOT_FOUND, "an empty index finds nothing");
    for (uint32_t i = 0; i < 300; ++i) {
        const View view{(i / 3) * 256, i % 3 == 1 ? 65U : 64U, i % 3 == 2 ? 7U : 1U};
        Check(find(view) == ViewIndex::NOT_FOUND, "a view that was not added is not found");
        index.Reserve(views.size(), hash_of);
        views.push_back(view);
        index.Insert(hash(view), i);
    }
    for (uint32_t i = 0; i < views.size(); ++i) {
        Check(find(views[i]) == i, "every added view is found");
    }
    const std::vector<View> before = views;
    std::erase_if(views, [](const View& view) { return view.offset % 512 == 0; });
    index.Rebuild(views.size(), hash_of);
    for (const View& view : before) {
        const uint32_t position = find(view);
        Check(view.offset % 512 == 0 ? position == ViewIndex::NOT_FOUND
                                     : position < views.size() && views[position] == view,
              "a rebuilt index only finds the views left");
    }
}

} // namespace

int main() {
    try {
        TestOverlapUncoveredGaps();
        TestGpuToCpuAddressRemapAndBigPageSkip();
        TestViewIndex();
        std::printf("lot5_buffer_transfers: %u checks passed\n", g_checks);
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FAIL: %s\n", ex.what());
        return 1;
    }
}
