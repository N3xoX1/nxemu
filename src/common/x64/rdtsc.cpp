// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>

#include <immintrin.h>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <linux/perf_event.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "common/steady_clock.h"
#include "common/uint128.h"
#include "common/x64/rdtsc.h"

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

uint64_t detail::MedianRDTSCFrequency(std::array<uint64_t, 3> samples)
{
    // Rejected samples are 0 and sort first: take the median of the ones left.
    std::sort(samples.begin(), samples.end());
    const auto rejected =
        static_cast<size_t>(std::count(samples.begin(), samples.end(), uint64_t{0}));
    return rejected == samples.size() ? 0 : samples[(rejected + samples.size() - 1) / 2];
}

namespace
{

struct ClockSample
{
    uint64_t tsc;
    int64_t ns;
};

// The clock read with the TSC at its middle, from the tightest of 16 pairs: a preemption between
// the two reads only makes a pair wider.
ClockSample PairedSample()
{
    ClockSample best{};
    uint64_t best_width = ~uint64_t{0};
    for (int i = 0; i < 16; ++i)
    {
        const uint64_t before = FencedRDTSC();
        const int64_t ns = SteadyClock::Now().time_since_epoch().count();
        const uint64_t after = FencedRDTSC();
        if (after - before < best_width)
        {
            best_width = after - before;
            best = {before + best_width / 2, ns};
        }
    }
    return best;
}

uint64_t MeasureRDTSCFrequency(std::chrono::milliseconds window)
{
    const ClockSample start = PairedSample();
    // Spin: a sleep rounds up to the system timer period, about 15.6 ms on Windows
    const int64_t until = start.ns + std::chrono::nanoseconds{window}.count();
    while (SteadyClock::Now().time_since_epoch().count() < until)
    {
        _mm_pause();
    }
    const ClockSample end = PairedSample();
    if (end.tsc <= start.tsc)
    {
        return 0;
    }
    return detail::CalculateRDTSCFrequency(end.tsc - start.tsc, end.ns - start.ns);
}

// The rate the kernel already calibrated, or 0
uint64_t KernelRDTSCFrequency()
{
#if defined(__linux__)
    perf_event_attr attr{};
    attr.type = PERF_TYPE_SOFTWARE;
    attr.size = sizeof(attr);
    attr.config = PERF_COUNT_SW_DUMMY;
    attr.disabled = 1;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    const int fd = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
    if (fd < 0)
    {
        return 0;
    }
    uint64_t frequency = 0;
    const long page_size = sysconf(_SC_PAGESIZE);
    void * const mapping = mmap(nullptr, static_cast<size_t>(page_size), PROT_READ, MAP_SHARED, fd, 0);
    if (mapping != MAP_FAILED)
    {
        const auto * page = static_cast<const volatile perf_event_mmap_page *>(mapping);
        uint32_t sequence;
        bool has_time;
        uint32_t mult;
        uint16_t shift;
        do
        {
            sequence = page->lock;
            std::atomic_signal_fence(std::memory_order_seq_cst);
            has_time = page->cap_user_time;
            mult = page->time_mult;
            shift = page->time_shift;
            std::atomic_signal_fence(std::memory_order_seq_cst);
        } while (page->lock != sequence);
        // ns = (tsc * mult) >> shift
        if (has_time && mult != 0 && shift < 64)
        {
            frequency = MultiplyAndDivide64(1'000'000'000ULL, uint64_t{1} << shift, mult);
        }
        munmap(mapping, static_cast<size_t>(page_size));
    }
    close(fd);
    return IsValidTSCFrequency(frequency) ? frequency : 0;
#elif defined(_WIN32)
    // The Hyper-V reference TSC page, mapped when virtualization-based security is on:
    // 100 ns units = (tsc * scale) >> 64
    using NtQuerySystemInformationFn = LONG(WINAPI *)(ULONG, PVOID, ULONG, PULONG);
    constexpr ULONG SystemHypervisorSharedPageInformation = 0xC5;
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll)
    {
        return 0;
    }
    const auto query = reinterpret_cast<NtQuerySystemInformationFn>(
        reinterpret_cast<void *>(GetProcAddress(ntdll, "NtQuerySystemInformation")));
    if (!query)
    {
        return 0;
    }
    const volatile uint64_t * page = nullptr;
    ULONG size = 0;
    if (query(SystemHypervisorSharedPageInformation, &page, sizeof(page), &size) < 0 || size != sizeof(page) || !page)
    {
        return 0;
    }
    const uint32_t sequence = static_cast<uint32_t>(page[0]);
    const uint64_t scale = page[1];
    if (sequence == 0 || scale <= 10'000'000)
    {
        return 0;
    }
    const uint64_t frequency = GetFixedPoint64Factor(10'000'000, scale);
    // Trust it only if a short measurement agrees within 0.1 %
    const uint64_t measured = MeasureRDTSCFrequency(std::chrono::milliseconds{2});
    const uint64_t difference = frequency > measured ? frequency - measured : measured - frequency;
    return IsValidTSCFrequency(frequency) && measured != 0 && difference <= measured / 1000 ? frequency : 0;
#else
    return 0;
#endif
}

} // namespace

uint64_t EstimateRDTSCFrequency()
{
    if (const uint64_t frequency = KernelRDTSCFrequency(); frequency != 0)
    {
        return frequency;
    }
    // A preemption during a window skews one sample: keep the median.
    return detail::MedianRDTSCFrequency({MeasureRDTSCFrequency(std::chrono::milliseconds{10}),
                                         MeasureRDTSCFrequency(std::chrono::milliseconds{10}),
                                         MeasureRDTSCFrequency(std::chrono::milliseconds{10})});
}

} // namespace Common::X64
