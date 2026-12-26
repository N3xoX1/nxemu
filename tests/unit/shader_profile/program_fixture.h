// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "container_fixture.h"
#include <cstdint>
#include <string>

namespace ProgramFixture {
using ContainerFixture::Put;
// A Switch 1 program NVN's way, at 0x100 in otherwise empty bytes: a vertex program that writes the
// vectors of the mask, or a fragment program that reads them.
inline std::string Program(bool vertex, uint32_t vectors, uint64_t instruction) {
    std::string bytes(0x200, '\0');
    Put(bytes, 0x100, 0x12345678, 4);
    Put(bytes, 0x130, vertex ? 1 | (3 << 5) | (1 << 10) : 2 | (3 << 5) | (5 << 10), 4);
    for (uint32_t i = 0; i < 8; ++i)
        if ((vectors >> i) & 1) {
            if (vertex) bytes[0x130 + 0x36 + i / 2] |= static_cast<char>(i % 2 ? 0xf0 : 0x0f);
            else bytes[0x130 + 0x18 + i] = '\xaa';
        }
    Put(bytes, 0x180, instruction, 8);
    Put(bytes, 0x188, instruction + 1, 8);
    Put(bytes, 0x190, 0xE2400FFFFF87000FULL, 8); // branch to itself
    return bytes;
}
// LZMA with literals only: five bytes of properties, then the stream.
inline std::string Lzma(const std::string& bytes) {
    std::string out(5, '\0');
    Put(out, 1, 1 << 16, 4);
    std::vector<uint16_t> literals(0x300, 1024);
    uint16_t match = 1024;
    uint64_t low = 0;
    uint32_t range = 0xffffffff;
    uint8_t cache = 0;
    size_t held = 1;
    const auto shift = [&] {
        if (low < 0xff000000 || low >> 32) {
            for (; held; --held, cache = 0xff) out += static_cast<char>(cache + (low >> 32));
            cache = static_cast<uint8_t>(low >> 24);
        }
        ++held;
        low = (low & 0xffffff) << 8;
    };
    const auto put = [&](uint16_t& probability, uint32_t bit) {
        const uint32_t bound = (range >> 11) * probability;
        if (bit) {
            low += bound;
            range -= bound;
            probability = static_cast<uint16_t>(probability - (probability >> 5));
        } else {
            range = bound;
            probability = static_cast<uint16_t>(probability + ((2048 - probability) >> 5));
        }
        for (; range < 1 << 24; range <<= 8) shift();
    };
    for (const char c : bytes) {
        put(match, 0);
        for (uint32_t symbol = 1, i = 8; i--;) {
            const uint32_t bit = (static_cast<uint8_t>(c) >> i) & 1;
            put(literals[symbol], bit);
            symbol = symbol << 1 | bit;
        }
    }
    for (int i = 0; i < 5; ++i) shift();
    return out;
}
} // namespace ProgramFixture
