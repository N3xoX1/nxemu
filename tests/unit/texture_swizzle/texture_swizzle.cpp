// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string_view>
#include <vector>

#include "yuzu_video_core/engines/dma_remap.h"
#include "yuzu_video_core/textures/decoders.h"
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#include "yuzu_video_core/textures/swizzle_x64.h"
#endif

namespace {
using namespace Tegra::Texture;

struct Region {
    uint32_t bpp, width, height, depth, block_height, block_depth;
    uint32_t alignment, x, y, columns, lines, pitch;
    bool subrect;
};

void Check(const Region& r, std::mt19937& rng) {
    constexpr SwizzleTable offsets = MakeSwizzleTable();
    const uint32_t pitch = r.subrect ? r.pitch : r.columns * r.bpp;
    // The packed subrect API addresses whole elements, even across a sector boundary.
    const uint32_t element_size = r.subrect && 16 % r.bpp != 0 ? r.bpp : 1;
    const uint32_t stride = ((r.width + (1U << r.alignment) - 1) >> r.alignment) << r.alignment;
    const uint32_t blocks_x = (stride * r.bpp + 63) / 64;
    const uint32_t blocks_y = (r.height + (8U << r.block_height) - 1) >> (3 + r.block_height);
    const uint32_t blocks_z = (r.depth + (1U << r.block_depth) - 1) >> r.block_depth;
    const uint32_t block_bytes = 512U << (r.block_height + r.block_depth);

    // Check both directions independently, including untouched padding and unaligned buffers.
    std::vector<uint8_t> tiled(blocks_x * blocks_y * blocks_z * block_bytes + 1);
    std::vector<uint8_t> linear(pitch * (r.height * r.depth - 1) + r.columns * r.bpp + 3);
    std::generate(tiled.begin(), tiled.end(), [&] { return static_cast<uint8_t>(rng()); });
    std::generate(linear.begin(), linear.end(), [&] { return static_cast<uint8_t>(rng()); });
    std::vector<uint8_t> expected_tiled = tiled;
    std::vector<uint8_t> expected_linear = linear;
    // The subrect API packs consecutive slices without padding for origin_y.
    const uint32_t slice_rows = r.height - r.y;
    uint32_t remaining = r.lines;
    for (uint32_t z = 0; z < r.depth; ++z) {
        const uint32_t rows = std::min(remaining, r.height - r.y);
        remaining -= rows;
        for (uint32_t row = 0; row < rows; ++row) {
            const uint32_t y = r.y + row;
            for (uint32_t col = 0; col < r.columns * r.bpp; ++col) {
                const uint32_t byte = col % element_size;
                const uint32_t x = r.x * r.bpp + col - byte;
                const uint32_t block =
                    ((z >> r.block_depth) * blocks_y + (y >> (3 + r.block_height))) * blocks_x +
                    x / 64;
                const uint32_t gob = (z % (1U << r.block_depth)) * (1U << r.block_height) +
                                (y / 8) % (1U << r.block_height);
                const uint32_t t = 1 + block * block_bytes + gob * 512 + offsets[y % 8][x % 64] + byte;
                const uint32_t l = 3 + (z * slice_rows + row) * pitch + col;
                expected_tiled[t] = linear[l];
                expected_linear[l] = tiled[t];
            }
        }
    }
    std::vector<uint8_t> actual_tiled = tiled;
    std::vector<uint8_t> actual_linear = linear;
    std::span<uint8_t> dst = std::span{actual_tiled}.subspan(1);
    std::span<uint8_t> src = std::span{linear}.subspan(3);
    std::span<uint8_t> out = std::span{actual_linear}.subspan(3);
    std::span<uint8_t> in = std::span{tiled}.subspan(1);
    if (r.subrect) {
        SwizzleSubrect(dst, src, r.bpp, r.width, r.height, r.depth, r.x, r.y, r.columns, r.lines,
                       r.block_height, r.block_depth, pitch);
        UnswizzleSubrect(out, in, r.bpp, r.width, r.height, r.depth, r.x, r.y, r.columns, r.lines,
                         r.block_height, r.block_depth, pitch);
    } else {
        SwizzleTexture(dst, src, r.bpp, r.width, r.height, r.depth, r.block_height, r.block_depth,
                       r.alignment);
        UnswizzleTexture(out, in, r.bpp, r.width, r.height, r.depth, r.block_height, r.block_depth,
                         r.alignment);
    }
    if (expected_tiled != actual_tiled || expected_linear != actual_linear) {
        std::fprintf(stderr,
                     "%s mismatch: bpp=%u %ux%ux%u block=%u,%u alignment=%u "
                     "origin=%u,%u extent=%u,%u pitch=%u\n",
                     expected_tiled != actual_tiled ? "swizzle" : "unswizzle", r.bpp, r.width,
                     r.height, r.depth, r.block_height, r.block_depth, r.alignment, r.x, r.y,
                     r.columns, r.lines, pitch);
        std::exit(EXIT_FAILURE);
    }
}

template <typename F>
double MedianMicros(F copy, size_t bytes) {
    copy();
    using Clock = std::chrono::steady_clock;
    const int repeats = std::max(2, 16 * 1024 * 1024 / static_cast<int>(bytes));
    std::array<double, 11> times{};
    for (double& time : times) {
        const Clock::time_point start = Clock::now();
        for (int i = 0; i < repeats; ++i) {
            copy();
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        time = std::chrono::duration<double, std::micro>(Clock::now() - start).count() / repeats;
    }
    std::sort(times.begin(), times.end());
    return times[times.size() / 2];
}

void BenchmarkRemap() {
    using namespace Tegra::Engines;
    constexpr size_t pixels = 1920 * 1080;
    constexpr size_t bytes = 4 * pixels;
    const RemapShuffle bgra{4, 4, 16, {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15},
                            {}, {}, false};
    std::vector<uint8_t> src(bytes), reference(bytes), output(bytes);
    for (size_t i = 0; i < bytes; ++i) {
        src[i] = static_cast<uint8_t>(i * 13 + i / 113);
    }
    const double scalar = MedianMicros(
        [&] { for (size_t i = 0; i < bytes; i += 4) {
            reference[i] = src[i + 2];
            reference[i + 1] = src[i + 1];
            reference[i + 2] = src[i];
            reference[i + 3] = src[i + 3];
        } }, bytes);
    const double selected = MedianMicros(
        [&] { ApplyRemapShuffle(bgra, src.data(), output.data(), pixels); }, bytes);
    if (reference != output) {
        std::fprintf(stderr, "RGBA to BGRA remap mismatch\n");
        std::exit(EXIT_FAILURE);
    }
    std::printf("RGBA to BGRA 1920x1080 scalar %.3f us, selected %.3f us\n", scalar, selected);
}

void Benchmark(uint32_t bpp, uint32_t width, uint32_t height, uint32_t block_height, bool subrect, uint32_t x = 0) {
    const uint32_t pitch = width * bpp;
    std::vector<uint8_t> tiled(CalculateSize(true, bpp, width + x, height, 1, block_height, 0), 42);
    std::vector<uint8_t> linear(pitch * height, 17);
    for (bool write_tiled : {false, true}) {
        auto copy = [&] {
            std::vector<uint8_t>& dst = write_tiled ? tiled : linear;
            std::vector<uint8_t>& src = write_tiled ? linear : tiled;
            if (subrect) {
                (write_tiled ? SwizzleSubrect : UnswizzleSubrect)(dst, src, bpp, width + x, height,
                                                                  1, x, 0, width, height,
                                                                  block_height, 0, pitch, 0);
            } else {
                (write_tiled ? SwizzleTexture : UnswizzleTexture)(dst, src, bpp, width, height, 1,
                                                                  block_height, 0, 0);
            }
        };
        std::printf("%s %ux%u bpp=%u bh=%u x=%u %s %.3f us\n", subrect ? "rect" : "full", width,
                    height, bpp, block_height, x, write_tiled ? "swizzle" : "unswizzle",
                    MedianMicros(copy, linear.size()));
    }
}
} // namespace

int main(int argc, char** argv) {
    const bool benchmark = argc == 2 && std::string_view{argv[1]} == "--benchmark";
    const char* env = std::getenv("NXEMU_SWIZZLE_SIMD");
    const std::string_view requested = env ? env : "default";
    if (benchmark) {
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
        const X64::Kernel kernel = X64::SelectKernel();
        const char* selected = kernel == X64::Kernel::Avx512 ? "avx512"
                             : kernel == X64::Kernel::Avx2   ? "avx2"
                                                             : "sse2";
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
        const char* selected = "neon";
#else
        const char* selected = "portable";
#endif
        if (requested != "default" && requested != selected) {
            std::printf("Skipping unsupported kernel %s\n", env);
            return 0;
        }
        std::printf("Checking and benchmarking %s\n", selected);
    }
    std::mt19937 rng{123};
    for (uint32_t bpp : {1, 2, 3, 4, 6, 8, 12, 16}) {
        for (uint32_t width : {1, 7, 16, 31, 63, 64, 65, 129}) {
            for (uint32_t height : {1, 7, 8, 9, 33}) {
                Check({bpp, width, height, 3, 1, 1, 5, 0, 0, width, height * 3, 0, false}, rng);
            }
        }
    }
    for (uint32_t bpp : {1, 2, 4, 8, 16}) {
        Check({bpp, 192, 24, 3, 1, 1, 8, 0, 0, 192, 72, 0, false}, rng);
    }
    for (uint32_t bpp : {3, 6, 12}) {
        Check({bpp, 155, 35, 3, 2, 1, 0, 3, 1, 97, 40, 97 * bpp, true}, rng);
    }
    for (uint32_t bpp : {1, 2, 4, 8, 16}) {
        Check({bpp, 256, 64, 1, 3, 0, 0, 64, 8, 128, 48, 128 * bpp, true}, rng);
        // DMA can repeat or overlap linear rows with a short pitch.
        Check({bpp, 193, 16, 1, 0, 0, 0, 1, 0, 192, 16, 17, true}, rng);
        for (uint32_t x = 0; x < 64; ++x) {
            Check({bpp, 199, 35, 3, x % 4, x % 3, 0, x, x % 8, 135 - x, 47, (135 - x) * bpp + 7,
                   true},
                  rng);
            Check({bpp, 80, 9, 1, 0, 0, 0, x, 1, x % 17, x % 9, (x % 17) * bpp, true}, rng);
        }
    }
    if (benchmark) {
        Benchmark(4, 1280, 720, 4, false);
        Benchmark(4, 1920, 1080, 3, false);
        Benchmark(4, 1279, 720, 4, false);
        Benchmark(1, 1919, 1080, 3, false);
        Benchmark(4, 1280, 720, 4, true);
        Benchmark(16, 320, 720, 4, true);
        Benchmark(1, 1919, 1080, 3, true, 1);
        Benchmark(4, 64, 64, 1, false);
        Benchmark(4, 8, 8, 0, false);
        if (requested == "default") {
            BenchmarkRemap();
        }
    }
}
