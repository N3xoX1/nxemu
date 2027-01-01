// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Hand-encoded ASTC blocks and their expected texels, computed with the formulas of the
// ASTC specification (C.2.17 weights, C.2.19 LDR interpolation, C.2.22/C.2.24 errors).
// Shared by the CPU and the GPU decoder tests.

#pragma once

#include <array>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace AstcSpec {

using Block = std::array<uint8_t, 16>;

struct Case {
    std::string name;
    Block block{};
    uint32_t block_w = 4;
    uint32_t block_h = 4;
    bool srgb = false;
    std::vector<uint32_t> expected; // RGBA8 texels, R in the low byte
};

inline void Put(Block& b, uint32_t pos, uint32_t bits, uint64_t value) {
    for (uint32_t i = 0; i < bits; ++i) {
        if ((value >> i) & 1) {
            b[(pos + i) / 8] |= static_cast<uint8_t>(1u << ((pos + i) % 8));
        }
    }
}

// Weights are stored from bit 127 downward
inline void PutWeight(Block& b, uint32_t pos, uint32_t bits, uint64_t value) {
    for (uint32_t i = 0; i < bits; ++i) {
        if ((value >> i) & 1) {
            const uint32_t bit = 127 - (pos + i);
            b[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
        }
    }
}

inline uint32_t Replicate(uint32_t value, uint32_t bits, uint32_t to) {
    uint32_t result = 0;
    int shift = static_cast<int>(to) - static_cast<int>(bits);
    while (shift > -static_cast<int>(bits)) {
        result |= shift >= 0 ? value << shift : value >> -shift;
        shift -= static_cast<int>(bits);
    }
    return result & ((1u << to) - 1);
}

// C.2.17: bit replication to 6 bits, then values above 32 move up by one
inline uint32_t UnquantizeWeight(uint32_t value, uint32_t bits) {
    const uint32_t w = Replicate(value, bits, 6);
    return w > 32 ? w + 1 : w;
}

// C.2.19: endpoints widen to 16 bits (sRGB: low byte 0x80), the texel is the top 8 bits
inline uint32_t Interpolate(uint32_t e0, uint32_t e1, uint32_t weight, bool srgb) {
    const uint32_t c0 = srgb ? ((e0 << 8) | 0x80) : ((e0 << 8) | e0);
    const uint32_t c1 = srgb ? ((e1 << 8) | 0x80) : ((e1 << 8) | e1);
    return ((c0 * (64 - weight) + c1 * weight + 32) / 64) >> 8;
}

inline uint32_t Pack(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return r | (g << 8) | (b << 16) | (a << 24);
}

constexpr uint32_t MAGENTA = 0xFFFF00FF;

// 4x4 block, 4x4 weight grid. Block mode layout 0 (W = B + 4, H = A + 2), A = 2, B = 0.
// The grid matches the block, so every texel takes its own weight unchanged.
inline uint32_t Mode4x4(uint32_t weight_bits) {
    // weight range index R (3 bits) and H bit for plain binary ranges
    uint32_t r = 0, h = 0;
    switch (weight_bits) {
    case 1: r = 2; break;          // 0..1
    case 2: r = 4; break;          // 0..3
    case 3: r = 7; break;          // 0..7
    case 4: r = 4; h = 1; break;   // 0..15
    case 5: r = 7; h = 1; break;   // 0..31
    }
    return ((r >> 1) & 3) | ((r & 1) << 4) | (2u << 5) | (h << 9);
}

// One partition, CEM 4 (LA direct): e0 = (l0, l0, l0, a0), e1 = (l1, l1, l1, a1)
inline Case MakeLA(const std::string& name, uint32_t l0, uint32_t l1, uint32_t a0, uint32_t a1,
                   const std::array<uint32_t, 16>& q, uint32_t weight_bits, bool srgb) {
    Case c{name};
    c.srgb = srgb;
    Put(c.block, 0, 11, Mode4x4(weight_bits));
    Put(c.block, 11, 2, 0);
    Put(c.block, 13, 4, 4);
    Put(c.block, 17, 8, l0);
    Put(c.block, 25, 8, l1);
    Put(c.block, 33, 8, a0);
    Put(c.block, 41, 8, a1);
    for (uint32_t i = 0; i < 16; ++i) {
        PutWeight(c.block, i * weight_bits, weight_bits, q[i]);
    }
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t w = UnquantizeWeight(q[i], weight_bits);
        const uint32_t l = Interpolate(l0, l1, w, srgb);
        c.expected.push_back(Pack(l, l, l, Interpolate(a0, a1, w, srgb)));
    }
    return c;
}

// One partition, CEM 8 (RGB direct), values ordered so no blue contraction happens
inline Case MakeRGB(const std::string& name, std::array<uint32_t, 6> v,
                    const std::array<uint32_t, 16>& q, uint32_t weight_bits, bool srgb) {
    if (v[1] + v[3] + v[5] < v[0] + v[2] + v[4]) {
        std::swap(v[0], v[1]);
        std::swap(v[2], v[3]);
        std::swap(v[4], v[5]);
    }
    Case c{name};
    c.srgb = srgb;
    Put(c.block, 0, 11, Mode4x4(weight_bits));
    Put(c.block, 11, 2, 0);
    Put(c.block, 13, 4, 8);
    for (uint32_t i = 0; i < 6; ++i) {
        Put(c.block, 17 + i * 8, 8, v[i]);
    }
    for (uint32_t i = 0; i < 16; ++i) {
        PutWeight(c.block, i * weight_bits, weight_bits, q[i]);
    }
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t w = UnquantizeWeight(q[i], weight_bits);
        c.expected.push_back(Pack(Interpolate(v[0], v[1], w, srgb),
                                  Interpolate(v[2], v[3], w, srgb),
                                  Interpolate(v[4], v[5], w, srgb), Interpolate(255, 255, w, srgb)));
    }
    return c;
}

inline Case MakeError(const std::string& name, const Block& block, uint32_t bw, uint32_t bh) {
    Case c{name, block, bw, bh};
    c.expected.assign(bw * bh, MAGENTA);
    return c;
}

inline std::vector<Case> BuildCases() {
    std::vector<Case> cases;
    std::mt19937 rng{1234};
    auto byte = [&] { return static_cast<uint32_t>(rng() & 0xFF); };

    // Fixed ramps: every weight value of each plain binary range
    for (const uint32_t bits : {1u, 2u, 3u, 4u, 5u}) {
        if (bits * 16 > 128 - 17 - 32 || bits * 16 < 24) {
            continue;
        }
        std::array<uint32_t, 16> q{};
        for (uint32_t i = 0; i < 16; ++i) {
            q[i] = i % (1u << bits);
        }
        for (const bool srgb : {false, true}) {
            cases.push_back(MakeLA("la ramp " + std::to_string(bits) + "-bit" +
                                       (srgb ? " srgb" : ""),
                                   0, 255, 255, 0, q, bits, srgb));
            cases.push_back(MakeLA("la ramp " + std::to_string(bits) + "-bit 3..250" +
                                       (srgb ? " srgb" : ""),
                                   3, 250, 17, 201, q, bits, srgb));
        }
    }
    // Random endpoints and weights
    for (int n = 0; n < 200; ++n) {
        const bool srgb = (n & 1) != 0;
        std::array<uint32_t, 16> q{};
        if (n % 4 < 2) {
            for (auto& w : q) {
                w = rng() & 15;
            }
            cases.push_back(MakeLA("la random " + std::to_string(n), byte(), byte(), byte(),
                                   byte(), q, 4, srgb));
        } else {
            for (auto& w : q) {
                w = rng() & 3;
            }
            cases.push_back(MakeRGB("rgb random " + std::to_string(n),
                                    {byte(), byte(), byte(), byte(), byte(), byte()}, q, 2,
                                    srgb));
        }
    }

    // Reserved block mode (low four bits zero): error block
    cases.push_back(MakeError("reserved block mode", Block{}, 4, 4));
    {
        // 6x6 block, 6x4 grid of 4-bit weights (96 bits) and CEM 12 (8 values): 15 color
        // bits are left where the smallest range needs 21 (C.2.22)
        Block b{};
        Put(b, 0, 11, 2 | (2u << 5) | (2u << 7) | (1u << 9));
        Put(b, 11, 2, 0);
        Put(b, 13, 4, 12);
        for (uint32_t i = 17; i < 32; ++i) {
            Put(b, i, 1, (i * 7) & 1);
        }
        for (uint32_t i = 0; i < 24; ++i) {
            PutWeight(b, i * 4, 4, (i * 5) & 15);
        }
        cases.push_back(MakeError("too few color bits", b, 6, 6));
    }
    {
        // Three partitions of CEM 12: 24 color values, more than 18 (C.2.22)
        Block b{};
        Put(b, 0, 11, Mode4x4(2));
        Put(b, 11, 2, 2);
        Put(b, 13, 10, 5);
        Put(b, 23, 6, 12u << 2);
        for (uint32_t i = 29; i < 96; ++i) {
            Put(b, i, 1, (i * 13 >> 2) & 1);
        }
        for (uint32_t i = 0; i < 16; ++i) {
            PutWeight(b, i * 2, 2, i & 3);
        }
        cases.push_back(MakeError("more than 18 color values", b, 4, 4));
    }
    {
        // CEM 2 (HDR luminance): the LDR profile decodes it to the error color
        Block b{};
        Put(b, 0, 11, Mode4x4(2));
        Put(b, 11, 2, 0);
        Put(b, 13, 4, 2);
        Put(b, 17, 32, 0x12345678);
        cases.push_back(MakeError("hdr endpoint mode", b, 4, 4));
    }
    {
        // Layout 9 (W = A + 6, H = B + 6), 9x9 grid of 1-bit weights: 81 weights, more than 64
        Block b{};
        Put(b, 0, 11, 0x4 | (3u << 5) | 0x100 | (3u << 9));
        Put(b, 11, 2, 0);
        Put(b, 13, 4, 0);
        Put(b, 17, 16, 0xFF00);
        cases.push_back(MakeError("more than 64 weights", b, 12, 12));
    }
    {
        // 4x4 grid of 1-bit weights: 16 weight bits, fewer than 24
        Block b{};
        Put(b, 0, 11, Mode4x4(1));
        Put(b, 11, 2, 0);
        Put(b, 13, 4, 0);
        Put(b, 17, 16, 0xFF00);
        cases.push_back(MakeError("fewer than 24 weight bits", b, 4, 4));
    }
    for (const bool srgb : {false, true}) {
        // LDR void extent: the texels are the top 8 bits of the 16-bit color
        Case c{std::string("void extent") + (srgb ? " srgb" : "")};
        c.srgb = srgb;
        Put(c.block, 0, 9, 0x1FC);
        Put(c.block, 10, 2, 3);
        Put(c.block, 12, 52, ~uint64_t{0});
        const uint32_t rgba[4]{0x12FF, 0x80C0, 0xFE7F, 0x0180};
        for (uint32_t i = 0; i < 4; ++i) {
            Put(c.block, 64 + i * 16, 16, rgba[i]);
        }
        c.expected.assign(16, Pack(rgba[0] >> 8, rgba[1] >> 8, rgba[2] >> 8, rgba[3] >> 8));
        cases.push_back(c);
    }
    for (const bool empty : {false, true}) {
        // A void extent of a part of the texture: s from 16 to 32 and t from 8 to 9 (C.2.23), or
        // t from 9 to 9, which is an error
        Case c{std::string("void extent of a ") + (empty ? "empty" : "small") + " area"};
        Put(c.block, 0, 9, 0x1FC);
        Put(c.block, 10, 2, 3);
        Put(c.block, 12, 13, 16);
        Put(c.block, 25, 13, 32);
        Put(c.block, 38, 13, empty ? 9 : 8);
        Put(c.block, 51, 13, 9);
        Put(c.block, 64, 32, 0x80C0'12FF);
        Put(c.block, 96, 32, 0x0180'FE7F);
        c.expected.assign(16, empty ? MAGENTA : Pack(0x12, 0x80, 0xFE, 0x01));
        cases.push_back(c);
    }
    {
        // CEM 4 with 31 color bits: four values of range 0..191, one trit and 6 bits each. They are
        // an incomplete group of five, whose missing highest trit bit is zero (C.2.12). The weight
        // bit that follows is one here and would change the trit of the last value.
        Case c{"incomplete trit group"};
        Put(c.block, 0, 11, Mode4x4(5));
        Put(c.block, 11, 2, 0);
        Put(c.block, 13, 4, 4);
        const uint32_t trits = 0x60; // trits 0, 0, 0, 0 (and 2)
        Put(c.block, 17, 6, 0b000000);
        Put(c.block, 23, 2, trits & 3);
        Put(c.block, 25, 6, 0b111110);
        Put(c.block, 31, 2, (trits >> 2) & 3);
        Put(c.block, 33, 6, 0b100000);
        Put(c.block, 39, 1, (trits >> 4) & 1);
        Put(c.block, 40, 6, 0b010000);
        Put(c.block, 46, 2, (trits >> 5) & 3);
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t q = i * 2 + 1;
            PutWeight(c.block, i * 5, 5, q);
            // Bits fedcb0 with trit 0 unquantize to fedcb000f >> 2 (C.2.13)
            const uint32_t w = UnquantizeWeight(q, 5);
            const uint32_t l = Interpolate(0, 0b111110001 >> 2, w, false);
            c.expected.push_back(
                Pack(l, l, l, Interpolate(0b100000001 >> 2, 0b010000000 >> 2, w, false)));
        }
        cases.push_back(c);
    }
    return cases;
}

} // namespace AstcSpec
