// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The SSE4.1 ASTC decoder and BC1/BC3 encoder give the same bytes as the plain versions.
// The sources are included to reach their per-block functions.

#include <cstdio>
#include <random>

#include "yuzu_video_core/textures/astc.cpp"
#include "yuzu_video_core/textures/bcn.cpp"

namespace {

int failures = 0;
size_t fast_blocks = 0;
size_t all_blocks = 0;

void CheckAstc(const std::array<uint8_t, 16>& block, uint32_t bw, uint32_t bh) {
    for (const bool srgb : {false, true}) {
        std::array<uint32_t, 12 * 12> expected{};
        std::array<uint32_t, 12 * 12> got{};
        Tegra::Texture::ASTC::DecompressBlock(block, bw, bh, expected, srgb);
        Tegra::Texture::ASTC::DecompressBlockFast(block, bw, bh, got, srgb);
        ++all_blocks;
#ifdef ARCHITECTURE_x86_64
        std::array<uint32_t, 12 * 12> direct{};
        fast_blocks += Common::GetCPUCaps().sse4_1 &&
                       Tegra::Texture::ASTC::FastLDR::Decode(block, bw, bh, direct, srgb);
#endif
        for (uint32_t i = 0; i < bw * bh; ++i) {
            if (expected[i] != got[i]) {
                if (failures++ < 10) {
                    std::printf("FAIL astc %ux%u srgb=%d mode=%03X texel %u: %08X want %08X\n", bw,
                                bh, srgb, (block[0] | block[1] << 8) & 0x7FF, i, got[i],
                                expected[i]);
                }
                break;
            }
        }
    }
}

void TestAstc(std::mt19937_64& rng) {
    static constexpr uint32_t SIZES[][2]{{4, 4},  {5, 4},  {5, 5},  {6, 5},   {6, 6},
                                         {8, 5},  {8, 6},  {8, 8},  {10, 5},  {10, 6},
                                         {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    for (const auto& [bw, bh] : SIZES) {
        for (uint32_t mode = 0; mode < 2048; ++mode) {
            for (uint32_t run = 0; run < 24; ++run) {
                std::array<uint8_t, 16> block;
                const uint64_t words[2]{rng(), rng()};
                std::memcpy(block.data(), words, sizeof(block));
                block[0] = static_cast<uint8_t>(mode);
                block[1] = static_cast<uint8_t>((block[1] & 0xF8) | (mode >> 8));
                if (run < 8) {
                    // One partition: random bits rarely give a valid block with more
                    block[1] &= 0xE7;
                } else if (run < 16) {
                    // The same LDR endpoint mode for every partition
                    block[2] = static_cast<uint8_t>(block[2]);
                    block[3] &= 0xE7 & ~0x80;
                    block[2] &= 0x7F;
                }
                CheckAstc(block, bw, bh);
            }
        }
        for (uint32_t run = 0; run < 64; ++run) {
            std::array<uint8_t, 16> block;
            const uint64_t words[2]{rng(), rng()};
            std::memcpy(block.data(), words, sizeof(block));
            block[0] = 0xFC;
            block[1] = static_cast<uint8_t>((block[1] & 0xF0) | (run % 2 ? 0xD : rng() & 0xF) | 1);
            CheckAstc(block, bw, bh);
        }
    }
}

void TestBcn(std::mt19937_64& rng) {
    static constexpr uint32_t WIDTH = 254; // Not a multiple of four: partial blocks too
    static constexpr uint32_t HEIGHT = 253;
    static constexpr uint32_t COLS = (WIDTH + 3) / 4;
    static constexpr uint32_t ROWS = (HEIGHT + 3) / 4;
    for (uint32_t run = 0; run < 48; ++run) {
        std::vector<uint8_t> image(WIDTH * HEIGHT * 4);
        const uint32_t kind = run % 6;
        for (uint32_t y = 0; y < HEIGHT; ++y) {
            for (uint32_t x = 0; x < WIDTH; ++x) {
                for (uint32_t c = 0; c < 4; ++c) {
                    const uint32_t noise = static_cast<uint32_t>(rng());
                    uint32_t value = 0;
                    switch (kind) {
                    case 0: value = noise; break;
                    case 1: value = x + y * (c + 1) + noise % 5; break;
                    case 2: value = (x / 4 + y / 4) * (c + 3); break; // Single color blocks
                    case 3: value = (noise & 1) ? 255 : 0; break;
                    case 4: value = 100 + noise % 3; break;
                    default: value = (x * x + y * c) / 16 + noise % 20; break;
                    }
                    if (c == 3 && run % 3 == 0) {
                        value = 255;
                    }
                    image[(y * WIDTH + x) * 4 + c] = static_cast<uint8_t>(value);
                }
            }
        }
        std::vector<uint8_t> bc1(COLS * ROWS * 8);
        std::vector<uint8_t> bc3(COLS * ROWS * 16);
        Tegra::Texture::BCN::CompressBC1(image, WIDTH, HEIGHT, 1, bc1);
        Tegra::Texture::BCN::CompressBC3(image, WIDTH, HEIGHT, 1, bc3);
        for (uint32_t by = 0; by < ROWS; ++by) {
            for (uint32_t bx = 0; bx < COLS; ++bx) {
                uint8_t plain[64]{};
                uint8_t opaque[64]{};
                bool any_alpha = false;
                for (uint32_t i = 0; i < 16; ++i) {
                    const uint32_t x = bx * 4 + i % 4;
                    const uint32_t y = by * 4 + i / 4;
                    if (x >= WIDTH || y >= HEIGHT) {
                        continue;
                    }
                    const uint8_t* const texel = &image[(y * WIDTH + x) * 4];
                    std::memcpy(plain + i * 4, texel, 4);
                    if (texel[3] >= 128) {
                        std::memcpy(opaque + i * 4, texel, 3);
                        opaque[i * 4 + 3] = 255;
                    } else {
                        any_alpha = true;
                    }
                }
                uint8_t want1[8];
                uint8_t want3[16];
                stb_compress_bc1_block(want1, opaque, any_alpha, STB_DXT_NORMAL);
                stb_compress_bc3_block(want3, plain, STB_DXT_NORMAL);
                const size_t index = by * COLS + bx;
                if (std::memcmp(want1, &bc1[index * 8], 8) != 0 && failures++ < 10) {
                    std::printf("FAIL bc1 image %u block %u,%u\n", run, bx, by);
                }
                if (std::memcmp(want3, &bc3[index * 16], 16) != 0 && failures++ < 10) {
                    std::printf("FAIL bc3 image %u block %u,%u\n", run, bx, by);
                }
            }
        }
    }
}

} // namespace

int main() {
    std::mt19937_64 rng(20261226);
    TestAstc(rng);
    TestBcn(rng);
    std::printf("%zu astc blocks (%zu on the fast path), %d failures\n", all_blocks, fast_blocks,
                failures);
    return failures == 0 ? 0 : 1;
}
