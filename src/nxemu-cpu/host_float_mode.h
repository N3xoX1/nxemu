// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

// Emulator code called from guest code (memory callbacks, the clock) runs with the host float mode:
// the guest's flush-to-zero and rounding must not change its results, and its float exceptions must
// not reach the guest FPSR. The guest MXCSR, sticky flags included, is back as it was on return.
// In the usual case (same control bits, no new flag) this only reads MXCSR twice.
class HostFloatMode
{
public:
#if defined(_M_X64) || defined(__x86_64__)
    explicit HostFloatMode(uint32_t host_mxcsr) noexcept :
        m_guest(_mm_getcsr())
    {
        if (host_mxcsr != 0 && ((m_guest ^ host_mxcsr) & ~kFlags) != 0)
        {
            _mm_setcsr((host_mxcsr & ~kFlags) | (m_guest & kFlags));
        }
    }
    ~HostFloatMode()
    {
        if (_mm_getcsr() != m_guest)
        {
            _mm_setcsr(m_guest);
        }
    }

    // MXCSR of the calling host thread
    static uint32_t Current() noexcept
    {
        return _mm_getcsr();
    }
#else
    explicit HostFloatMode(uint32_t) noexcept
    {
    }
    static uint32_t Current() noexcept
    {
        return 0;
    }
#endif
    HostFloatMode(const HostFloatMode &) = delete;
    HostFloatMode & operator=(const HostFloatMode &) = delete;

private:
#if defined(_M_X64) || defined(__x86_64__)
    static constexpr uint32_t kFlags = 0x3F;  // IE DE ZE OE UE PE sticky flags
    uint32_t m_guest;
#endif
};
