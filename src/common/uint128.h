// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <utility>

#ifdef _MSC_VER
#include <intrin.h>
#pragma intrinsic(__umulh)
#pragma intrinsic(_umul128)
#pragma intrinsic(_udiv128)
#else
#include <cstring>
#endif

namespace Common
{

// This function multiplies 2 uint64_t values and divides it by a uint64_t value.
[[nodiscard]] static inline uint64_t MultiplyAndDivide64(uint64_t a, uint64_t b, uint64_t d)
{
#ifdef _MSC_VER
    std::array<uint64_t, 2> r{};
    r[0] = _umul128(a, b, &r[1]);
    uint64_t remainder;
#if _MSC_VER < 1923
    return udiv128(r[1], r[0], d, &remainder);
#else
    return _udiv128(r[1], r[0], d, &remainder);
#endif
#else
    const uint64_t diva = a / d;
    const uint64_t moda = a % d;
    const uint64_t divb = b / d;
    const uint64_t modb = b % d;
    return diva * b + moda * divb + moda * modb / d;
#endif
}

// This function multiplies 2 uint64_t values and produces a 128-bit value;
[[nodiscard]] static inline std::array<uint64_t, 2> Multiply64Into128(uint64_t a, uint64_t b)
{
    std::array<uint64_t, 2> result;
#ifdef _MSC_VER
    result[0] = _umul128(a, b, &result[1]);
#else
    unsigned __int128 tmp = a;
    tmp *= b;
    std::memcpy(&result, &tmp, sizeof(std::array<uint64_t, 2>));
#endif
    return result;
}

[[nodiscard]] static inline uint64_t GetFixedPoint64Factor(uint64_t numerator, uint64_t divisor)
{
#ifdef __SIZEOF_INT128__
    const auto base = static_cast<unsigned __int128>(numerator) << 64ULL;
    return static_cast<uint64_t>(base / divisor);
#elif defined(_M_X64) || defined(_M_ARM64)
    std::array<uint64_t, 2> r = {0, numerator};
    uint64_t remainder;
#if _MSC_VER < 1923
    return udiv128(r[1], r[0], divisor, &remainder);
#else
    return _udiv128(r[1], r[0], divisor, &remainder);
#endif
#else
    // This one is bit more inaccurate.
    return MultiplyAndDivide64(std::numeric_limits<uint64_t>::max(), numerator, divisor);
#endif
}

[[nodiscard]] static inline uint64_t MultiplyHigh(uint64_t a, uint64_t b)
{
#ifdef __SIZEOF_INT128__
    return (static_cast<unsigned __int128>(a) * static_cast<unsigned __int128>(b)) >> 64;
#elif defined(_M_X64) || defined(_M_ARM64)
    return __umulh(a, b); // MSVC
#else
    // Generic fallback
    const uint64_t a_lo = uint32_t(a);
    const uint64_t a_hi = a >> 32;
    const uint64_t b_lo = uint32_t(b);
    const uint64_t b_hi = b >> 32;

    const uint64_t a_x_b_hi = a_hi * b_hi;
    const uint64_t a_x_b_mid = a_hi * b_lo;
    const uint64_t b_x_a_mid = b_hi * a_lo;
    const uint64_t a_x_b_lo = a_lo * b_lo;

    const uint64_t carry_bit = (static_cast<uint64_t>(static_cast<uint32_t>(a_x_b_mid)) +
                                static_cast<uint64_t>(static_cast<uint32_t>(b_x_a_mid)) + (a_x_b_lo >> 32)) >>
                               32;

    const uint64_t multhi = a_x_b_hi + (a_x_b_mid >> 32) + (b_x_a_mid >> 32) + carry_bit;

    return multhi;
#endif
}

// This function divides a 128-bit value by a uint32_t value and produces two uint64_t values:
// the result of division and the remainder
[[nodiscard]] static inline std::pair<uint64_t, uint64_t> Divide128On32(std::array<uint64_t, 2> dividend, uint32_t divisor)
{
    uint64_t remainder = dividend[0] % divisor;
    uint64_t accum = dividend[0] / divisor;
    if (dividend[1] == 0)
        return {accum, remainder};
    // We ignore dividend[1] / divisor as that overflows
    const uint64_t first_segment = (dividend[1] % divisor) << 32;
    accum += (first_segment / divisor) << 32;
    const uint64_t second_segment = (first_segment % divisor) << 32;
    accum += (second_segment / divisor);
    remainder += second_segment % divisor;
    if (remainder >= divisor)
    {
        accum++;
        remainder -= divisor;
    }
    return {accum, remainder};
}

} // namespace Common
