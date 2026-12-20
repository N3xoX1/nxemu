// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_common/hex_util.h"

namespace Common
{

std::vector<uint8_t> HexStringToVector(std::string_view str, bool little_endian)
{
    std::vector<uint8_t> out(str.size() / 2);
    if (little_endian)
    {
        for (std::size_t index = out.size(); index-- > 0;)
        {
            const std::size_t i = index * 2;
            out[index] = (ToHexNibble(str[i]) << 4) | ToHexNibble(str[i + 1]);
        }
    }
    else
    {
        for (std::size_t i = 0; i + 1 < str.size(); i += 2)
        {
            out[i / 2] = (ToHexNibble(str[i]) << 4) | ToHexNibble(str[i + 1]);
        }
    }
    return out;
}

} // namespace Common
