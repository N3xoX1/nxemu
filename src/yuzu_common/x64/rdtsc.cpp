// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <thread>

#include "yuzu_common/steady_clock.h"
#include "yuzu_common/uint128.h"
#include "yuzu_common/x64/rdtsc.h"

namespace Common::X64
{

template <uint64_t Nearest>
static uint64_t RoundToNearest(uint64_t value)
{
    const auto mod = value % Nearest;
    return mod >= (Nearest / 2) ? (value - mod + Nearest) : (value - mod);
}

uint64_t detail::CalculateRDTSCFrequency(uint64_t ticks, int64_t elapsed_ns)
{
    // A suspended host or a broken timer is not a useful calibration sample.
    if (elapsed_ns <= 0 || elapsed_ns > 10'000'000'000LL || ticks == 0)
    {
        return 0;
    }
    const uint64_t timer_diff = static_cast<uint64_t>(elapsed_ns);
    // Check the quotient before integer division (including the MSVC 128-bit quotient limit).
    const double frequency = static_cast<double>(ticks) * 1'000'000'000.0 / timer_diff;
    if (frequency < 1'000'000.0 || frequency > 100'000'000'000.0)
    {
        return 0;
    }
    return RoundToNearest<100'000>(MultiplyAndDivide64(ticks, 1'000'000'000ULL, timer_diff));
}

static uint64_t MeasureRDTSCFrequency()
{
    const auto start_time = SteadyClock::Now();
    const uint64_t tsc_start = FencedRDTSC();
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    const auto end_time = SteadyClock::Now();
    const uint64_t tsc_end = FencedRDTSC();
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(end_time - start_time).count();
    if (tsc_end <= tsc_start)
    {
        return 0;
    }
    return detail::CalculateRDTSCFrequency(tsc_end - tsc_start, elapsed);
}

uint64_t detail::MedianRDTSCFrequency(std::array<uint64_t, 3> samples)
{
    // Rejected samples are 0 and sort first: take the median of the ones left.
    std::sort(samples.begin(), samples.end());
    const auto rejected =
        static_cast<size_t>(std::count(samples.begin(), samples.end(), uint64_t{0}));
    return rejected == samples.size() ? 0 : samples[(rejected + samples.size() - 1) / 2];
}

uint64_t EstimateRDTSCFrequency()
{
    // Discard the first result measuring the rdtsc.
    FencedRDTSC();
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
    FencedRDTSC();

    // A preemption between the clock and TSC reads skews one sample: keep the median.
    return detail::MedianRDTSCFrequency(
        {MeasureRDTSCFrequency(), MeasureRDTSCFrequency(), MeasureRDTSCFrequency()});
}

} // namespace Common::X64
