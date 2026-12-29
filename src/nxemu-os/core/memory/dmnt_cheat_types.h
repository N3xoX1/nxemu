// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>
#include <nxemu-module-spec/operating_system.h>
#include <cstdint>

namespace Core::Memory {

struct MemoryRegionExtents {
    uint64_t base{};
    uint64_t size{};
};

struct CheatProcessMetadata {
    uint64_t process_id{};
    uint64_t title_id{};
    MemoryRegionExtents main_nso_extents{};
    MemoryRegionExtents heap_extents{};
    MemoryRegionExtents alias_extents{};
    MemoryRegionExtents aslr_extents{};
    std::array<uint8_t, 0x20> main_nso_build_id{};
};

// These are resource limits, not fixed storage allocations.
inline constexpr std::size_t MaxCheatTextBytes = CHEAT_FILE_TEXT_MAX_BATCH_BYTES;
inline constexpr std::size_t MaxCheatEntries = 8192;
inline constexpr std::size_t MaxCheatNameBytes = 1024;
inline constexpr std::size_t MaxCheatOpcodes = 16384;
inline constexpr std::size_t MaxCheatProgramOpcodes = 262144;

struct CheatDefinition {
    std::string readable_name;
    std::vector<uint32_t> opcodes;
};

struct CheatEntry {
    bool enabled{};
    bool is_master{};
    uint32_t cheat_id{};
    std::string source{};
    CheatDefinition definition{};
};

} // namespace Core::Memory
