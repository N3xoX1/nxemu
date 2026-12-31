// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "fixture.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dma_pusher.h"
#include "yuzu_video_core/engines/kepler_memory.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/texture_cache/texture_cache_base.h"

namespace TextureReadbackTest {
using Fermi = Tegra::Engines::Fermi2D;
inline Fermi::Surface Surface(GPUVAddr addr, uint32_t width, uint32_t height, Tegra::RenderTargetFormat format) {
    Fermi::Surface surface{};
    surface.format = format;
    surface.width = width;
    surface.height = height;
    surface.depth = 1;
    surface.addr_lower = static_cast<uint32_t>(addr);
    surface.addr_upper = static_cast<uint32_t>(addr >> 32);
    return surface;
}
inline Fermi::Config Config(uint32_t width, uint32_t height) {
    return {.operation = Fermi::Operation::SrcCopy,
            .filter = Fermi::Filter::Point,
            .must_accelerate = true,
            .dst_x0 = 0,
            .dst_y0 = 0,
            .dst_x1 = static_cast<int32_t>(width),
            .dst_y1 = static_cast<int32_t>(height),
            .src_x0 = 0,
            .src_y0 = 0,
            .src_x1 = static_cast<int32_t>(width),
            .src_y1 = static_cast<int32_t>(height)};
}

template <typename Cache, typename Scheduler, typename Check>
void Verify(Cache& cache, Scheduler& scheduler, CopyFixture& memory, Check check) {
    using Tegra::RenderTargetFormat;
    // One CPU request straddles the 64-image submission limit. Distinct bytes
    // catch premature staging reuse. A clean second read must not submit again.
    constexpr uint32_t side = 64;
    constexpr uint32_t bytes = side * side * 4;
    constexpr uint32_t count = 65;
    constexpr RenderTargetFormat format = RenderTargetFormat::A8B8G8R8_UNORM;
    std::vector<uint8_t> expected(bytes * count);
    std::vector<uint8_t> actual(expected.size(), 0);
    const Fermi::Config config = Config(side, side);
    const bool serial = std::getenv("NXEMU_SERIAL_TEXTURE_READBACK") != nullptr;
    memory.gpu.WriteBlockUnsafe(CopyFixture::Destination, actual.data(), actual.size());
    std::array<double, 21> samples{};
    constexpr size_t warmup = 3;
    for (size_t pass = 0; pass < warmup + samples.size(); ++pass) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t offset = i * bytes;
            const Fermi::Surface source = Surface(CopyFixture::Source + offset, side, side, format);
            const Fermi::Surface dest = Surface(CopyFixture::Destination + offset, side, side, format);
            std::fill_n(expected.data() + offset, bytes, static_cast<uint8_t>(i + pass + 1));
            memory.gpu.WriteBlockUnsafe(source.Address(), expected.data() + offset, bytes);
            cache.WriteMemory(source.Address(), bytes);
            check(cache.BlitImage(Fermi::DecodeSurface(dest), Fermi::DecodeSurface(source), config), "seed multi-image readback");
        }
        // Exclude the setup blits from the measurements. Keep one round with pending
        // writes to check the ordering of blit and readback in the same submission.
        if (pass != 0) scheduler.Finish();
        const uint64_t before = scheduler.CurrentTick();
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        cache.DownloadMemory(CopyFixture::Destination, actual.size());
        const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - start;
        if (pass >= warmup) {
            samples[pass - warmup] = std::chrono::duration<double, std::micro>(elapsed).count();
        }
        const uint64_t submitted = scheduler.CurrentTick() - before;
        check(submitted == (serial ? count : 2), "bounded texture submissions");
        memory.gpu.ReadBlockUnsafe(CopyFixture::Destination, actual.data(), actual.size());
        check(actual == expected, "distinct GPU data across two readback batches");
        cache.DownloadMemory(CopyFixture::Destination, actual.size());
        check(scheduler.CurrentTick() == before + submitted, "clean second read");
    }
    std::sort(samples.begin(), samples.end());
    std::fprintf(stderr, "Texture readback: %u images, %u submissions, median_us=%.3f p95_us=%.3f\n",
                 count, serial ? count : 2u, samples[samples.size() / 2], samples[19]);
    cache.UnmapMemory(CopyFixture::Source, expected.size());
    cache.UnmapMemory(CopyFixture::Destination, expected.size());
    scheduler.Finish();
}
} // namespace TextureReadbackTest
