// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>

#include "common/cityhash.h"
#include <cstdint>
#include "yuzu_video_core/textures/texture.h"
#include "video_settings.h"

using Tegra::Texture::TICEntry;
using Tegra::Texture::TSCEntry;

namespace Tegra::Texture {

std::array<float, 4> TSCEntry::BorderColor() const noexcept {
    // sRGB conversion of the border color is skipped because it breaks shadows in some games
    // (e.g. Xenoblade).
    return border_color;
}

float TSCEntry::MaxAnisotropy() const noexcept {
    const bool is_suitable_mipmap_filter = mipmap_filter != TextureMipmapFilter::None;
    const bool has_regular_lods = min_lod_clamp == 0 && max_lod_clamp >= 256;
    const bool is_bilinear_filter = min_filter == TextureFilter::Linear &&
                                    reduction_filter == SamplerReduction::WeightedAverage;
    if (max_anisotropy == 0 && (!is_suitable_mipmap_filter || !has_regular_lods ||
                                !is_bilinear_filter || depth_compare_enabled)) {
        return 1.0f;
    }
    const AnisotropyMode anisotropic_settings = videoSettings.max_anisotropy;
    int32_t added_anisotropic{};
    if (anisotropic_settings == AnisotropyMode::Automatic) {
        added_anisotropic = videoSettings.resolution_info.up_scale >>
                            videoSettings.resolution_info.down_shift;
        added_anisotropic = std::max(added_anisotropic - 1, 0);
    } else {
        added_anisotropic = static_cast<uint32_t>(videoSettings.max_anisotropy) - 1U;
    }
    return static_cast<float>(1U << (max_anisotropy + added_anisotropic));
}

} // namespace Tegra::Texture

size_t std::hash<TICEntry>::operator()(const TICEntry& tic) const noexcept {
    return Common::CityHash64(reinterpret_cast<const char*>(&tic), sizeof tic);
}

size_t std::hash<TSCEntry>::operator()(const TSCEntry& tsc) const noexcept {
    return Common::CityHash64(reinterpret_cast<const char*>(&tsc), sizeof tsc);
}
