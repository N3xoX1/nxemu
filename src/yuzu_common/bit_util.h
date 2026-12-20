// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <bit>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Common
{

/// Gets the size of a specified type T in bits.
template <typename T>
[[nodiscard]] constexpr std::size_t BitSize()
{
    return sizeof(T) * CHAR_BIT;
}

[[nodiscard]] constexpr uint32_t MostSignificantBit32(const uint32_t value)
{
    return 31U - static_cast<uint32_t>(std::countl_zero(value));
}

[[nodiscard]] constexpr uint32_t MostSignificantBit64(const uint64_t value)
{
    return 63U - static_cast<uint32_t>(std::countl_zero(value));
}

[[nodiscard]] constexpr uint32_t Log2Floor32(const uint32_t value)
{
    return MostSignificantBit32(value);
}

[[nodiscard]] constexpr uint32_t Log2Floor64(const uint64_t value)
{
    return MostSignificantBit64(value);
}

[[nodiscard]] constexpr uint32_t Log2Ceil32(const uint32_t value)
{
    const uint32_t log2_f = Log2Floor32(value);
    return log2_f + static_cast<uint32_t>((value ^ (1U << log2_f)) != 0U);
}

[[nodiscard]] constexpr uint32_t Log2Ceil64(const uint64_t value)
{
    const uint64_t log2_f = Log2Floor64(value);
    return static_cast<uint32_t>(log2_f + static_cast<uint64_t>((value ^ (1ULL << log2_f)) != 0ULL));
}

template <typename T>
    requires std::is_unsigned_v<T>
[[nodiscard]] constexpr bool IsPow2(T value)
{
    return std::has_single_bit(value);
}

template <typename T>
    requires std::is_integral_v<T>
[[nodiscard]] T NextPow2(T value)
{
    return static_cast<T>(1ULL << ((8U * sizeof(T)) - std::countl_zero(value - 1U)));
}

template <size_t bit_index, typename T>
    requires std::is_integral_v<T>
[[nodiscard]] constexpr bool Bit(const T value)
{
    static_assert(bit_index < BitSize<T>(), "bit_index must be smaller than size of T");
    return ((value >> bit_index) & T(1)) == T(1);
}

} // namespace Common
