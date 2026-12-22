// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Unswizzling on several threads must give the same bytes as on one.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string_view>
#include <vector>

#include "yuzu_video_core/textures/decoders.h"
#include "yuzu_video_core/textures/unswizzle_workers.h"

int main(int argc, char** argv) {
    using namespace Tegra::Texture;
    std::mt19937 random{1};
    std::vector<u8> input(96 << 20);
    std::generate(input.begin(), input.end(), [&] { return static_cast<u8>(random()); });
    const bool benchmark = argc == 2 && std::string_view{argv[1]} == "--benchmark";

    for (u32 test = 0; test < (benchmark ? 6U : 400U); ++test) {
        const u32 bytes_per_pixel = 1U << (benchmark ? 4U : random() % 5);
        const u32 width = benchmark ? 128U << (test / 2) : 1 + random() % 1100;
        const u32 height = benchmark ? 256U << (test / 2) : 1 + random() % 1100;
        const u32 depth = benchmark || random() % 8 != 0 ? 1 : 1 + random() % 4;
        const u32 block_height = benchmark ? 4 : random() % 6;
        const u32 block_depth = benchmark ? 0 : random() % 3;
        const u32 stride_alignment = benchmark ? 2 : random() % 4;
        const size_t size = size_t{width} * height * depth * bytes_per_pixel;
        std::vector<u8> serial(size + 64, 0xcd);
        std::vector<u8> parallel(size + 64, 0xcd);
        const auto run = [&](std::vector<u8>& output) {
            const auto begin = std::chrono::steady_clock::now();
            for (u32 i = 0; i < (benchmark ? 20U : 1U); ++i) {
                UnswizzleTexture({output.data(), size}, input, bytes_per_pixel, width, height, depth,
                                 block_height, block_depth, stride_alignment);
            }
            return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count();
        };
        const double serial_us = run(serial);
        double parallel_us;
        {
            UnswizzleWorkers workers;
            run(parallel); // starts the threads
            parallel_us = run(parallel);
        }
        if (serial != parallel) {
            std::fprintf(stderr, "FAIL: %ux%ux%u bpp %u block %u,%u\n", width, height, depth,
                         bytes_per_pixel, block_height, block_depth);
            return 1;
        }
        if (benchmark) {
            std::printf("%zu KiB: serial %.0f us, parallel %.0f us\n", size / 1024, serial_us / 20,
                        parallel_us / 20);
        }
    }
    std::puts("PASS: parallel unswizzle");
    return 0;
}
