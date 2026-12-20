// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Common::Literals
{

constexpr uint64_t operator""_KiB(unsigned long long int x)
{
    return 1024ULL * x;
}

constexpr uint64_t operator""_MiB(unsigned long long int x)
{
    return 1024_KiB * x;
}

constexpr uint64_t operator""_GiB(unsigned long long int x)
{
    return 1024_MiB * x;
}

constexpr uint64_t operator""_TiB(unsigned long long int x)
{
    return 1024_GiB * x;
}

constexpr uint64_t operator""_PiB(unsigned long long int x)
{
    return 1024_TiB * x;
}

} // namespace Common::Literals
