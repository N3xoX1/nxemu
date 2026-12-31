// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <compare>
#include <type_traits>

#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"
#include "yuzu_video_core/textures/texture.h"

namespace VideoCommon {

using Tegra::Texture::SwizzleSource;
using Tegra::Texture::TICEntry;
using VideoCore::Surface::PixelFormat;

/// Properties used to determine a image view
struct ImageViewInfo {
    explicit ImageViewInfo() noexcept = default;
    explicit ImageViewInfo(const TICEntry& config, int32_t base_layer) noexcept;
    explicit ImageViewInfo(ImageViewType type, PixelFormat format,
                           SubresourceRange range = {}) noexcept;

    std::strong_ordering operator<=>(const ImageViewInfo&) const noexcept = default;

    [[nodiscard]] size_t Hash() const noexcept {
        // Mix independently varying mip, layer and swizzle fields.
        const uint32_t swizzle = x_source | (uint32_t{y_source} << 8) | (uint32_t{z_source} << 16) |
                            (uint32_t{w_source} << 24);
        const uint64_t hash = static_cast<uint64_t>(type) * 0x9E3779B97F4A7C15ULL +
                         static_cast<uint64_t>(format) * 0xD6E8FEB86659FD93ULL +
                         static_cast<uint32_t>(range.base.level) * 0xBF58476D1CE4E5B9ULL +
                         static_cast<uint32_t>(range.base.layer) * 0x94D049BB133111EBULL +
                         static_cast<uint32_t>(range.extent.levels) * 0xC2B2AE3D27D4EB4FULL +
                         static_cast<uint32_t>(range.extent.layers) * 0x165667B19E3779F9ULL +
                         swizzle * 0x85EBCA77C2B2AE63ULL;
        return static_cast<size_t>(hash >> 32);
    }

    [[nodiscard]] bool IsRenderTarget() const noexcept;

    [[nodiscard]] std::array<SwizzleSource, 4> Swizzle() const noexcept {
        return std::array{
            static_cast<SwizzleSource>(x_source),
            static_cast<SwizzleSource>(y_source),
            static_cast<SwizzleSource>(z_source),
            static_cast<SwizzleSource>(w_source),
        };
    }

    ImageViewType type{};
    PixelFormat format{};
    SubresourceRange range;
    uint8_t x_source = static_cast<uint8_t>(SwizzleSource::R);
    uint8_t y_source = static_cast<uint8_t>(SwizzleSource::G);
    uint8_t z_source = static_cast<uint8_t>(SwizzleSource::B);
    uint8_t w_source = static_cast<uint8_t>(SwizzleSource::A);
};
static_assert(std::has_unique_object_representations_v<ImageViewInfo>);

} // namespace VideoCommon
