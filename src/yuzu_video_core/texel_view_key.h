// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include "yuzu_video_core/surface.h"

namespace VideoCommon {

struct TexelViewKey {
    uint32_t offset;
    uint32_t size;
    VideoCore::Surface::PixelFormat format;

    bool operator==(const TexelViewKey&) const = default;

    size_t Hash() const noexcept {
        // Aligned offsets must also contribute to the low bits of the slot.
        const uint64_t fields = (uint64_t{size} << 16) | static_cast<uint64_t>(format);
        return static_cast<size_t>((offset * 0x9E3779B97F4A7C15ULL + fields * 0xD6E8FEB86659FD93ULL) >> 32);
    }
};

} // namespace VideoCommon
