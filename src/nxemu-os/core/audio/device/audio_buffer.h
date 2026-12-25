// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace AudioCore {

struct AudioBuffer {
    /// Timestamp this buffer started playing.
    uint64_t start_timestamp;
    /// Timestamp this buffer should finish playing.
    uint64_t end_timestamp;
    /// Timestamp this buffer completed playing.
    int64_t played_timestamp;
    /// Game memory address for these samples.
    uint64_t samples;
    /// Unique identifier for this buffer.
    uint64_t tag;
    /// Size of the samples buffer.
    uint64_t size;
};

} // namespace AudioCore
