// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "common/asserts.h"

namespace Common
{

[[nodiscard]] constexpr uint8_t ToHexNibble(char c)
{
    if (c >= 65 && c <= 70)
    {
        return static_cast<uint8_t>(c - 55);
    }

    if (c >= 97 && c <= 102)
    {
        return static_cast<uint8_t>(c - 87);
    }

    return static_cast<uint8_t>(c - 48);
}

[[nodiscard]] std::vector<uint8_t> HexStringToVector(std::string_view str, bool little_endian);

template <std::size_t Size, bool le = false>
[[nodiscard]] constexpr std::array<uint8_t, Size> HexStringToArray(std::string_view str)
{
    ASSERT_MSG(Size * 2 <= str.size(), "Invalid string size");

    std::array<uint8_t, Size> out{};
    if (str.size() < Size * 2)
    {
        // The assert only logs in a release build.
        return out;
    }
    if constexpr (le)
    {
        for (std::size_t index = Size; index-- > 0;)
        {
            const std::size_t i = index * 2;
            out[index] = static_cast<uint8_t>((ToHexNibble(str[i]) << 4) | ToHexNibble(str[i + 1]));
        }
    }
    else
    {
        for (std::size_t i = 0; i < 2 * Size; i += 2)
        {
            out[i / 2] = static_cast<uint8_t>((ToHexNibble(str[i]) << 4) | ToHexNibble(str[i + 1]));
        }
    }
    return out;
}

template <typename ContiguousContainer>
[[nodiscard]] std::string HexToString(const ContiguousContainer & data, bool upper = true)
{
    static_assert(std::is_same_v<typename ContiguousContainer::value_type, uint8_t>,
                  "Underlying type within the contiguous container must be uint8_t.");

    constexpr std::size_t pad_width = 2;

    std::string out;
    out.reserve(std::size(data) * pad_width);

    const auto format_str = fmt::runtime(upper ? "{:02X}" : "{:02x}");
    for (const uint8_t c : data)
    {
        out += fmt::format(format_str, c);
    }

    return out;
}

[[nodiscard]] constexpr std::array<uint8_t, 16> AsArray(const char (&data)[33])
{
    return HexStringToArray<16>(data);
}

[[nodiscard]] constexpr std::array<uint8_t, 32> AsArray(const char (&data)[65])
{
    return HexStringToArray<32>(data);
}

} // namespace Common
