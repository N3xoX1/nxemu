// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstring>
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif

namespace AudioCore::Renderer::X64Simd
{

// Require both CPU support and OS context switching for YMM / ZMM state.
enum class Kernel
{
    Sse2,
    Avx2,
    Avx512
};

struct Features
{
    bool ssse3{};
    bool sse41{};
    bool sse42{};
    bool bmi1{};
    bool bmi2{};
    bool avx{};
    bool fma{};
    bool avx2{};
    bool avx512f{};
    bool avx512bw{};
    bool avx512vl{};
    // True when 512-bit ZMM instructions execute without Intel-style turbo frequency downclocking
    // (AMD Zen 4/5+). Older Intel AVX-512 parts (Skylake-X / Ice / Tiger / Rocket Lake) prefer AVX2
    // by default to preserve package boost clocks.
    bool avx512_no_downclock{};
};

inline Features DetectFeatures() noexcept
{
    static const Features cached = []() noexcept {
        Features f{};
        bool is_amd = false;
#if defined(_MSC_VER)
        int regs[4]{};
        __cpuid(regs, 0);
        const int max_leaf = regs[0];
        char vendor[12];
        std::memcpy(vendor + 0, &regs[1], 4);
        std::memcpy(vendor + 4, &regs[3], 4);
        std::memcpy(vendor + 8, &regs[2], 4);
        is_amd = std::memcmp(vendor, "AuthenticAMD", 12) == 0;
        bool ymm = false;
        bool zmm = false;
        if (max_leaf >= 1)
        {
            __cpuid(regs, 1);
            const unsigned ecx = static_cast<unsigned>(regs[2]);
            f.ssse3 = (ecx & (1U << 9)) != 0;
            f.sse41 = (ecx & (1U << 19)) != 0;
            f.sse42 = (ecx & (1U << 20)) != 0;
            constexpr unsigned os_avx_bits = (1U << 26) | (1U << 27) | (1U << 28);
            if ((ecx & os_avx_bits) == os_avx_bits)
            {
                const auto xcr0 = _xgetbv(0);
                ymm = (xcr0 & 0x6) == 0x6;
                zmm = (xcr0 & 0xe6) == 0xe6;
                f.avx = ymm;
                f.fma = ymm && (ecx & (1U << 12)) != 0;
            }
        }
        if (max_leaf >= 7)
        {
            __cpuidex(regs, 7, 0);
            const unsigned ebx = static_cast<unsigned>(regs[1]);
            f.bmi1 = (ebx & (1U << 3)) != 0;
            f.bmi2 = (ebx & (1U << 8)) != 0;
            f.avx2 = ymm && (ebx & (1U << 5)) != 0;
            if (f.avx2 && zmm)
            {
                f.avx512f = (ebx & (1U << 16)) != 0;
                f.avx512bw = f.avx512f && (ebx & (1U << 30)) != 0;
                f.avx512vl = f.avx512f && (ebx & (1U << 31)) != 0;
            }
        }
#else
        unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
        if (__get_cpuid(0, &eax, &ebx, &ecx, &edx))
        {
            char vendor[12];
            std::memcpy(vendor + 0, &ebx, 4);
            std::memcpy(vendor + 4, &edx, 4);
            std::memcpy(vendor + 8, &ecx, 4);
            is_amd = std::memcmp(vendor, "AuthenticAMD", 12) == 0;
        }
        __builtin_cpu_init();
        f.ssse3 = __builtin_cpu_supports("ssse3");
        f.sse41 = __builtin_cpu_supports("sse4.1");
        f.sse42 = __builtin_cpu_supports("sse4.2");
        f.bmi1 = __builtin_cpu_supports("bmi");
        f.bmi2 = __builtin_cpu_supports("bmi2");
        f.avx = __builtin_cpu_supports("avx");
        f.fma = f.avx && __builtin_cpu_supports("fma");
        f.avx2 = f.avx && __builtin_cpu_supports("avx2");
        f.avx512f = f.avx2 && __builtin_cpu_supports("avx512f");
        f.avx512bw = f.avx512f && __builtin_cpu_supports("avx512bw");
        f.avx512vl = f.avx512f && __builtin_cpu_supports("avx512vl");
#endif
        f.avx512_no_downclock = f.avx512f && is_amd;
        return f;
    }();
    return cached;
}

inline Kernel DetectKernel() noexcept
{
    const auto f = DetectFeatures();
    return f.avx512f ? Kernel::Avx512 : f.avx2 ? Kernel::Avx2
                                               : Kernel::Sse2;
}

inline Kernel DetectFastKernel() noexcept
{
    const auto f = DetectFeatures();
    return f.avx512_no_downclock ? Kernel::Avx512 : f.avx2 ? Kernel::Avx2
                                                           : Kernel::Sse2;
}

} // namespace AudioCore::Renderer::X64Simd
