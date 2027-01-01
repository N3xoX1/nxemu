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
    std::vector<uint8_t> input(96 << 20);
    std::generate(input.begin(), input.end(), [&] { return static_cast<uint8_t>(random()); });
    const bool benchmark = argc == 2 && std::string_view{argv[1]} == "--benchmark";

    for (uint32_t test = 0; test < (benchmark ? 6U : 400U); ++test) {
        const uint32_t bytes_per_pixel = 1U << (benchmark ? 4U : random() % 5);
        const bool deep = !benchmark && random() % 4 == 0;
        const uint32_t max_size = deep ? 220 : 1100;
        const uint32_t width = benchmark ? 128U << (test / 2) : 1 + random() % max_size;
        const uint32_t height = benchmark ? 256U << (test / 2) : 1 + random() % max_size;
        const uint32_t depth = deep ? 1 + random() % 70
                               : benchmark || random() % 8 != 0 ? 1 : 1 + random() % 4;
        const uint32_t block_height = benchmark ? 4 : random() % 6;
        const uint32_t block_depth = benchmark ? 0 : random() % 3;
        const uint32_t stride_alignment = benchmark ? 2 : random() % 4;
        const size_t size = size_t{width} * height * depth * bytes_per_pixel;
        std::vector<uint8_t> serial(size + 64, 0xcd);
        std::vector<uint8_t> parallel(size + 64, 0xcd);
        const auto run = [&](std::vector<uint8_t>& output) {
            const auto begin = std::chrono::steady_clock::now();
            for (uint32_t i = 0; i < (benchmark ? 20U : 1U); ++i) {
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
