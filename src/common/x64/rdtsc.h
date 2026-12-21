// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef _MSC_VER
#include <intrin.h>
#endif

#include <array>
#include <cstdint>

namespace Common::X64
{

#ifdef _MSC_VER
__forceinline static uint64_t FencedRDTSC()
{
    _mm_lfence();
    _ReadWriteBarrier();
    const uint64_t result = __rdtsc();
    _mm_lfence();
    _ReadWriteBarrier();
    return result;
}

// For clock reads: waits for earlier loads, but lets later instructions start
__forceinline static uint64_t OrderedRDTSC()
{
    _mm_lfence();
    _ReadWriteBarrier();
    const uint64_t result = __rdtsc();
    _ReadWriteBarrier();
    return result;
}
#else
static inline uint64_t FencedRDTSC()
{
    uint64_t eax;
    uint64_t edx;
    asm volatile("lfence\n\t"
                 "rdtsc\n\t"
                 "lfence\n\t"
                 : "=a"(eax), "=d"(edx));
    return (edx << 32) | eax;
}

// For clock reads: waits for earlier loads, but lets later instructions start
static inline uint64_t OrderedRDTSC()
{
    uint64_t eax;
    uint64_t edx;
    asm volatile("lfence\n\t"
                 "rdtsc\n\t"
                 : "=a"(eax), "=d"(edx));
    return (edx << 32) | eax;
}
#endif

// Deliberately broad bounds: reject corrupt measurements without tying this to a CPU model.
constexpr bool IsValidTSCFrequency(uint64_t frequency)
{
    return frequency >= 1'000'000 && frequency <= 100'000'000'000ULL;
}

uint64_t EstimateRDTSCFrequency();

namespace detail
{
uint64_t CalculateRDTSCFrequency(uint64_t ticks, int64_t elapsed_ns);
uint64_t MedianRDTSCFrequency(std::array<uint64_t, 3> samples);
} // namespace detail

} // namespace Common::X64
