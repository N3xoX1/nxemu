// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>
#include <nxemu-module-spec/operating_system.h>
#include "yuzu_common/common_types.h"

namespace Core::Memory {

struct MemoryRegionExtents {
    u64 base{};
    u64 size{};
};

struct CheatProcessMetadata {
    u64 process_id{};
    u64 title_id{};
    MemoryRegionExtents main_nso_extents{};
    MemoryRegionExtents heap_extents{};
    MemoryRegionExtents alias_extents{};
    MemoryRegionExtents aslr_extents{};
    std::array<u8, 0x20> main_nso_build_id{};
};

// These are resource limits, not fixed storage allocations.
inline constexpr std::size_t MaxCheatTextBytes = CheatFileText::MaxBatchBytes;
inline constexpr std::size_t MaxCheatEntries = 8192;
inline constexpr std::size_t MaxCheatNameBytes = 1024;
inline constexpr std::size_t MaxCheatOpcodes = 16384;
inline constexpr std::size_t MaxCheatProgramOpcodes = 262144;

struct CheatDefinition {
    std::string readable_name;
    std::vector<u32> opcodes;
};

struct CheatEntry {
    bool enabled{};
    bool is_master{};
    u32 cheat_id{};
    std::string source{};
    CheatDefinition definition{};
};

} // namespace Core::Memory
