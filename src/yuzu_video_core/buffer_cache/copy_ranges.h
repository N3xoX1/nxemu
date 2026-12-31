// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <limits>

#include "yuzu_video_core/ir/buffer_access.h"

namespace VideoCommon {

using IR::BufferCopy;

// MemoryTracker splits contiguous spans at 4 MiB boundaries. Merge only
// within a single buffer pair, preserving staging padding and GPU-owned holes.
inline bool ExtendCopy(BufferCopy& last, const BufferCopy& next) {
    if (last.size == 0 || next.size == 0 || next.src_offset < last.src_offset ||
        next.dst_offset < last.dst_offset || next.src_offset - last.src_offset != last.size ||
        next.dst_offset - last.dst_offset != last.size ||
        next.size > std::numeric_limits<size_t>::max() - last.size) {
        return false;
    }
    last.size += next.size;
    return true;
}

} // namespace VideoCommon
