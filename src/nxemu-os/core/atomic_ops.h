// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

#if _MSC_VER
#include <intrin.h>
#else
#include <cstring>
#endif

namespace Common {

#if _MSC_VER

template <typename T>
[[nodiscard]] inline bool AtomicCompareAndSwap(T* pointer, T value, T expected);
template <typename T>
[[nodiscard]] inline bool AtomicCompareAndSwap(T* pointer, T value, T expected, T& actual);

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint8_t>(uint8_t* pointer, uint8_t value, uint8_t expected) {
    const uint8_t result =
        _InterlockedCompareExchange8(reinterpret_cast<volatile char*>(pointer), value, expected);
    return result == expected;
}

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint16_t>(uint16_t* pointer, uint16_t value, uint16_t expected) {
    const uint16_t result =
        _InterlockedCompareExchange16(reinterpret_cast<volatile short*>(pointer), value, expected);
    return result == expected;
}

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint32_t>(uint32_t* pointer, uint32_t value, uint32_t expected) {
    const uint32_t result =
        _InterlockedCompareExchange(reinterpret_cast<volatile long*>(pointer), value, expected);
    return result == expected;
}

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint64_t>(uint64_t* pointer, uint64_t value, uint64_t expected) {
    const uint64_t result = _InterlockedCompareExchange64(reinterpret_cast<volatile __int64*>(pointer),
                                                     value, expected);
    return result == expected;
}

[[nodiscard]] inline bool AtomicCompareAndSwap(volatile uint64_t* pointer, std::array<uint64_t, 2> value, std::array<uint64_t, 2> expected) {
    return _InterlockedCompareExchange128(reinterpret_cast<volatile __int64*>(pointer), value[1],
                                          value[0],
                                          reinterpret_cast<__int64*>(expected.data())) != 0;
}

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint8_t>(uint8_t* pointer, uint8_t value, uint8_t expected, uint8_t& actual) {
    actual =
        _InterlockedCompareExchange8(reinterpret_cast<volatile char*>(pointer), value, expected);
    return actual == expected;
}

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint16_t>(uint16_t* pointer, uint16_t value, uint16_t expected,
                                                    uint16_t& actual) {
    actual =
        _InterlockedCompareExchange16(reinterpret_cast<volatile short*>(pointer), value, expected);
    return actual == expected;
}

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint32_t>(uint32_t* pointer, uint32_t value, uint32_t expected,
                                                    uint32_t& actual) {
    actual =
        _InterlockedCompareExchange(reinterpret_cast<volatile long*>(pointer), value, expected);
    return actual == expected;
}

template <>
[[nodiscard]] inline bool AtomicCompareAndSwap<uint64_t>(uint64_t* pointer, uint64_t value, uint64_t expected,
                                                    uint64_t& actual) {
    actual = _InterlockedCompareExchange64(reinterpret_cast<volatile __int64*>(pointer), value,
                                           expected);
    return actual == expected;
}

[[nodiscard]] inline bool AtomicCompareAndSwap(volatile uint64_t* pointer, std::array<uint64_t, 2> value, std::array<uint64_t, 2> expected,
                                               std::array<uint64_t, 2>& actual) {
    const bool result =
        _InterlockedCompareExchange128(reinterpret_cast<volatile __int64*>(pointer), value[1],
                                       value[0], reinterpret_cast<__int64*>(expected.data())) != 0;
    actual = expected;
    return result;
}

[[nodiscard]] inline std::array<uint64_t, 2> AtomicLoad128(volatile uint64_t* pointer) {
    std::array<uint64_t, 2> result{};
    _InterlockedCompareExchange128(reinterpret_cast<volatile __int64*>(pointer), result[1],
                                   result[0], reinterpret_cast<__int64*>(result.data()));
    return result;
}

#else

template <typename T>
[[nodiscard]] inline bool AtomicCompareAndSwap(T* pointer, T value, T expected) {
    return __sync_bool_compare_and_swap(pointer, expected, value);
}

[[nodiscard]] inline bool AtomicCompareAndSwap(uint64_t* pointer, std::array<uint64_t, 2> value, std::array<uint64_t, 2> expected) {
    unsigned __int128 value_a;
    unsigned __int128 expected_a;
    std::memcpy(&value_a, value.data(), sizeof(value));
    std::memcpy(&expected_a, expected.data(), sizeof(expected));
    return __sync_bool_compare_and_swap((unsigned __int128*)pointer, expected_a, value_a);
}

template <typename T>
[[nodiscard]] inline bool AtomicCompareAndSwap(T* pointer, T value, T expected, T& actual) {
    actual = __sync_val_compare_and_swap(pointer, expected, value);
    return actual == expected;
}

[[nodiscard]] inline bool AtomicCompareAndSwap(uint64_t* pointer, std::array<uint64_t, 2> value, std::array<uint64_t, 2> expected,
                                               std::array<uint64_t, 2>& actual) {
    unsigned __int128 value_a;
    unsigned __int128 expected_a;
    unsigned __int128 actual_a;
    std::memcpy(&value_a, value.data(), sizeof(value));
    std::memcpy(&expected_a, expected.data(), sizeof(expected));
    actual_a = __sync_val_compare_and_swap((unsigned __int128*)pointer, expected_a, value_a);
    std::memcpy(actual.data(), &actual_a, sizeof(actual));
    return actual_a == expected_a;
}

[[nodiscard]] inline std::array<uint64_t, 2> AtomicLoad128(uint64_t* pointer) {
    unsigned __int128 zeros_a = 0;
    unsigned __int128 result_a =
        __sync_val_compare_and_swap((unsigned __int128*)pointer, zeros_a, zeros_a);

    std::array<uint64_t, 2> result;
    std::memcpy(result.data(), &result_a, sizeof(result));
    return result;
}

#endif

} // namespace Common
