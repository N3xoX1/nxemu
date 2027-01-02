// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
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

/// Uses that threads reach in an order that changes have their own engine, so that with a chosen
/// seed one of them does not change the values of the others.
enum class RandomUse : std::uint32_t
{
    General,
    MemoryLayout,
    ThreadContext,
    Count,
};

/// The random engines of a module
class RandomEngines
{
public:
    static RandomEngines & Instance()
    {
        static RandomEngines instance;
        return instance;
    }

    /// Starts all the engines again: from the seed, or without one from a random state
    void Seed(std::optional<std::uint32_t> seed)
    {
        std::scoped_lock lock{m_mutex};
        std::array<std::uint32_t, 8> words{};
        if (seed)
        {
            words[0] = *seed;
        }
        else
        {
            words = Detail::SeedWords();
        }
        for (std::size_t use = 0; use < m_engines.size(); ++use)
        {
            std::array<std::uint32_t, 9> use_words{};
            std::copy(words.begin(), words.end(), use_words.begin());
            use_words.back() = static_cast<std::uint32_t>(use);
            std::seed_seq sequence(use_words.begin(), use_words.end());
            m_engines[use].seed(sequence);
        }
    }

    std::uint64_t Next(RandomUse use)
    {
        std::scoped_lock lock{m_mutex};
        return m_engines[static_cast<std::size_t>(use)]();
    }

private:
    RandomEngines()
    {
        Seed(std::nullopt);
    }

    std::mutex m_mutex;
    std::array<std::mt19937_64, static_cast<std::size_t>(RandomUse::Count)> m_engines;
};

/// A random 64-bit value, from engines seeded once per module or by RandomEngines::Seed
inline std::uint64_t RandomU64(RandomUse use = RandomUse::General)
{
    return RandomEngines::Instance().Next(use);
}

} // namespace Common
