// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The CPU ASTC decoder against texels computed with the ASTC specification formulas.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <span>
#include <vector>

#include "astc_blocks.h"
#include "yuzu_common/common_types.h"
#include "yuzu_video_core/textures/astc.h"

namespace {

void Decode(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t bw,
            uint32_t bh, std::span<uint8_t> out, bool srgb) {
#ifdef ASTC_OLD_API
    (void)srgb;
    Tegra::Texture::ASTC::Decompress(data, width, height, 1, bw, bh, out);
#else
    Tegra::Texture::ASTC::Decompress(data, width, height, 1, bw, bh, out, srgb);
#endif
}

// Decode time of a 2048x2048 texture made of the regular blocks of astc_blocks.h
void Bench(const std::vector<AstcSpec::Case>& cases) {
    for (const uint32_t size : {4u, 8u}) {
        const uint32_t blocks = (2048 / size) * (2048 / size);
        std::vector<uint8_t> data(blocks * 16);
        for (uint32_t i = 0; i < blocks; ++i) {
            std::copy(cases[i % 200].block.begin(), cases[i % 200].block.end(),
                      data.begin() + i * 16);
        }
        std::vector<uint8_t> out(2048 * 2048 * 4);
        std::vector<double> times;
        for (int run = 0; run < 9; ++run) {
            const auto start = std::chrono::steady_clock::now();
            Decode(data, 2048, 2048, size, size, out, false);
            times.push_back(std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - start)
                                .count());
        }
        std::sort(times.begin(), times.end());
        std::printf("cpu bench %ux%u 2048x2048: median %.2f ms (min %.2f, max %.2f)\n", size,
                    size, times[4], times[0], times[8]);
    }
}

} // namespace

int main(int argc, char** argv) {
    const std::vector<AstcSpec::Case> cases = AstcSpec::BuildCases();
    if (argc > 1 && std::string(argv[1]) == "bench") {
        Bench(cases);
        return 0;
    }
    int failed_cases = 0;
    int wrong_texels = 0;
    for (const AstcSpec::Case& c : cases) {
        std::vector<uint8_t> out(c.block_w * c.block_h * 4);
        Decode(c.block, c.block_w, c.block_h, c.block_w, c.block_h, out, c.srgb);
        int wrong = 0;
        for (size_t i = 0; i < c.expected.size(); ++i) {
            const uint32_t got = out[i * 4] | (out[i * 4 + 1] << 8) | (out[i * 4 + 2] << 16) |
                                 (static_cast<uint32_t>(out[i * 4 + 3]) << 24);
            if (got != c.expected[i]) {
                if (wrong == 0) {
                    std::printf("FAIL %-32s texel %zu: got %08X want %08X\n", c.name.c_str(), i,
                                got, c.expected[i]);
                }
                ++wrong;
            }
        }
        if (wrong != 0) {
            ++failed_cases;
            wrong_texels += wrong;
        }
    }
    std::printf("cpu astc: %zu cases, %d failed, %d wrong texels\n", cases.size(), failed_cases,
                wrong_texels);
    return failed_cases == 0 ? 0 : 1;
}
