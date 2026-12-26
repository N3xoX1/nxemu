// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "nxemu-audio/common/common.h"

namespace AudioCore::Renderer {

struct PerformanceEntryAddresses {
    uint64_t translated_address;
    uint64_t entry_start_time_offset;
    uint64_t header_entry_count_offset;
    uint64_t entry_processed_time_offset;
};

} // namespace AudioCore::Renderer
