// SPDX-License-Identifier: GPL-2.0-or-later
// A game can read one ASTC texture as UNORM and as sRGB: for every block size, each of the two
// formats must be a valid view of the other, and of no other block size.

#include <array>
#include <cstdio>
#include <utility>

#include "yuzu_video_core/compatible_formats.h"

using VideoCore::Surface::PixelFormat;

int main() {
    // clang-format off
    static constexpr std::array<std::pair<PixelFormat, PixelFormat>, 14> formats{{
        {PixelFormat::ASTC_2D_4X4_UNORM, PixelFormat::ASTC_2D_4X4_SRGB},
        {PixelFormat::ASTC_2D_5X4_UNORM, PixelFormat::ASTC_2D_5X4_SRGB},
        {PixelFormat::ASTC_2D_5X5_UNORM, PixelFormat::ASTC_2D_5X5_SRGB},
        {PixelFormat::ASTC_2D_6X5_UNORM, PixelFormat::ASTC_2D_6X5_SRGB},
        {PixelFormat::ASTC_2D_6X6_UNORM, PixelFormat::ASTC_2D_6X6_SRGB},
        {PixelFormat::ASTC_2D_8X5_UNORM, PixelFormat::ASTC_2D_8X5_SRGB},
        {PixelFormat::ASTC_2D_8X6_UNORM, PixelFormat::ASTC_2D_8X6_SRGB},
        {PixelFormat::ASTC_2D_8X8_UNORM, PixelFormat::ASTC_2D_8X8_SRGB},
        {PixelFormat::ASTC_2D_10X5_UNORM, PixelFormat::ASTC_2D_10X5_SRGB},
        {PixelFormat::ASTC_2D_10X6_UNORM, PixelFormat::ASTC_2D_10X6_SRGB},
        {PixelFormat::ASTC_2D_10X8_UNORM, PixelFormat::ASTC_2D_10X8_SRGB},
        {PixelFormat::ASTC_2D_10X10_UNORM, PixelFormat::ASTC_2D_10X10_SRGB},
        {PixelFormat::ASTC_2D_12X10_UNORM, PixelFormat::ASTC_2D_12X10_SRGB},
        {PixelFormat::ASTC_2D_12X12_UNORM, PixelFormat::ASTC_2D_12X12_SRGB},
    }};
    // clang-format on
    int failures = 0;
    for (std::size_t a = 0; a < formats.size(); ++a) {
        for (std::size_t b = 0; b < formats.size(); ++b) {
            const bool expected = a == b;
            if (VideoCore::Surface::IsViewCompatible(formats[a].first, formats[b].second, false, true) != expected ||
                VideoCore::Surface::IsViewCompatible(formats[a].second, formats[b].first, false, true) != expected) {
                std::fprintf(stderr, "FAIL: UNORM of size %zu and sRGB of size %zu\n", a, b);
                ++failures;
            }
        }
    }
    return failures == 0 ? 0 : 1;
}
