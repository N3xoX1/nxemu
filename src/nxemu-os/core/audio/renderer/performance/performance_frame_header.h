// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace AudioCore::Renderer {

struct PerformanceFrameHeaderVersion1 {
    /* 0x00 */ uint32_t magic; // "PERF"
    /* 0x04 */ uint32_t entry_count;
    /* 0x08 */ uint32_t detail_count;
    /* 0x0C */ uint32_t next_offset;
    /* 0x10 */ uint32_t total_processing_time;
    /* 0x14 */ uint32_t frame_index;
};
static_assert(sizeof(PerformanceFrameHeaderVersion1) == 0x18,
              "PerformanceFrameHeaderVersion1 has the wrong size!");

struct PerformanceFrameHeaderVersion2 {
    /* 0x00 */ uint32_t magic; // "PERF"
    /* 0x04 */ uint32_t entry_count;
    /* 0x08 */ uint32_t detail_count;
    /* 0x0C */ uint32_t next_offset;
    /* 0x10 */ uint32_t total_processing_time;
    /* 0x14 */ uint32_t voices_dropped;
    /* 0x18 */ uint64_t start_time;
    /* 0x20 */ uint32_t frame_index;
    /* 0x24 */ bool render_time_exceeded;
    /* 0x25 */ char unk25[0xB];
};
static_assert(sizeof(PerformanceFrameHeaderVersion2) == 0x30,
              "PerformanceFrameHeaderVersion2 has the wrong size!");

} // namespace AudioCore::Renderer
