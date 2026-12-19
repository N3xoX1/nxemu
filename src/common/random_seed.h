// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <random>

namespace Common
{

namespace Detail
{

inline std::uint64_t SplitMix64(std::uint64_t & state)
{
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/// Seed words for a random engine. std::random_device may be deterministic: on x86 libstdc++
/// reads RDRAND, which returns all ones on Zen 2 CPUs with old firmware while reporting success.
/// The words then come from clocks and addresses instead.
inline std::array<std::uint32_t, 8> SeedWords()
{
    std::array<std::uint32_t, 8> words{};
    bool usable = false;
    try
    {
        std::random_device device{};
        const std::uint32_t probe = device();
        for (std::uint32_t & word : words)
        {
            word = device();
        }
        // A working source essentially never returns one value nine times in a row
        usable = std::any_of(words.begin(), words.end(),
                             [probe](std::uint32_t word) { return word != probe; });
    }
    catch (...)
    {
        usable = false;
    }
    if (!usable)
    {
        std::uint64_t state =
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
            (static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count())
             << 1) ^
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&words));
        for (std::uint32_t & word : words)
        {
            word = static_cast<std::uint32_t>(SplitMix64(state));
        }
    }
    return words;
}

} // namespace Detail

/// A random 64-bit value from an engine seeded once per module
inline std::uint64_t RandomU64()
{
    static std::mutex mutex;
    static std::mt19937_64 engine = [] {
        const std::array<std::uint32_t, 8> words = Detail::SeedWords();
        std::seed_seq seed(words.begin(), words.end());
        return std::mt19937_64(seed);
    }();
    std::scoped_lock lock{mutex};
    return engine();
}

} // namespace Common
