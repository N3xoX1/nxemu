// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <span>

#include "common/alignment.h"
#include <cstdint>

namespace Service::Switch2 {

enum class NativeImageFormat : uint32_t {
    Rgba8 = 1,
    Rgb10A2 = 4,
    Rgba16Float = 5,
};

struct NativeImageLayout {
    uint32_t width;
    uint32_t height;
    uint64_t pitch;
    uint32_t block_height_log2;
    uint64_t size;
    uint64_t alignment;
};

// An InterModuleUserImagePreference: (width - 1) | (height - 1) << 16 at word 2, block height log2 at
// word 4, pitch in GOBs at word 5 and the format at word 6.
inline NativeImageLayout CalculateNativeImageLayout(const uint32_t* preference) {
    constexpr uint64_t GOB_WIDTH_BYTES = 64;
    constexpr uint64_t MAX_PITCH_GOBS = 4096;
    constexpr uint32_t MAX_BLOCK_HEIGHT_LOG2 = 8;
    constexpr uint32_t DEFAULT_BLOCK_HEIGHT_LOG2 = 7;
    constexpr uint64_t MIN_ALIGNMENT = 0x1000;

    NativeImageLayout layout{};
    layout.width = (preference[2] & 0xFFFF) + 1;
    layout.height = (preference[2] >> 16) + 1;
    const uint64_t pitch_gobs = preference[5];
    const uint32_t block_height_log2 = preference[4];
    const uint32_t bytes_per_pixel = static_cast<NativeImageFormat>(preference[6]) == NativeImageFormat::Rgba16Float ? 8 : 4;
    const uint64_t min_pitch_gobs = (uint64_t{layout.width} * bytes_per_pixel + GOB_WIDTH_BYTES - 1) / GOB_WIDTH_BYTES;
    if (block_height_log2 <= MAX_BLOCK_HEIGHT_LOG2 && pitch_gobs >= min_pitch_gobs && pitch_gobs <= MAX_PITCH_GOBS) {
        layout.pitch = pitch_gobs * GOB_WIDTH_BYTES;
        layout.block_height_log2 = block_height_log2;
    } else {
        layout.pitch = Common::AlignUp(uint64_t{layout.width} * bytes_per_pixel, GOB_WIDTH_BYTES);
        layout.block_height_log2 = DEFAULT_BLOCK_HEIGHT_LOG2;
    }
    const uint64_t block_rows = uint64_t{1} << layout.block_height_log2;
    layout.size = layout.pitch * Common::AlignUp(uint64_t{layout.height}, block_rows);
    layout.alignment = std::max<uint64_t>(GOB_WIDTH_BYTES * block_rows, MIN_ALIGNMENT);
    return layout;
}

inline NativeImageLayout CalculateNativeImageRequirements(std::span<const uint32_t, 16> preference, uint32_t count) {
    constexpr uint32_t BLOCK_LINEAR_KIND = 2;
    constexpr uint64_t PAGE_ALIGNMENT = 0x1000;

    NativeImageLayout layout = CalculateNativeImageLayout(preference.data());
    const bool is_window_block_image = count == 1 && preference[0] == 0 && preference[1] == BLOCK_LINEAR_KIND &&
                                       preference[3] == 0 && preference[4] >= 3 && preference[4] <= 8 &&
                                       (preference[6] == 1 || preference[6] == 4) && (preference[7] == 1 || preference[7] == 2) &&
                                       layout.pitch == uint64_t{preference[5]} * 64 &&
                                       std::all_of(preference.begin() + 8, preference.end(), [](uint32_t value) { return value == 0; });
    // These block images may start at any page of their pool.
    if (is_window_block_image) {
        layout.alignment = PAGE_ALIGNMENT;
    }
    return layout;
}

} // namespace Service::Switch2
