// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>

#include "yuzu_video_core/textures/texture.h"

namespace VideoCommon {

/// What a sampler does, as ImageInfo says what an image is: the backends never read the descriptor
struct SamplerInfo {
    SamplerInfo() = default;
    explicit SamplerInfo(const Tegra::Texture::TSCEntry& descriptor) noexcept;

    [[nodiscard]] bool IsMipmapped() const noexcept {
        return mipmap_filter != Tegra::Texture::TextureMipmapFilter::None;
    }

    Tegra::Texture::WrapMode wrap_u{};
    Tegra::Texture::WrapMode wrap_v{};
    Tegra::Texture::WrapMode wrap_p{};
    Tegra::Texture::TextureFilter mag_filter{Tegra::Texture::TextureFilter::Nearest};
    Tegra::Texture::TextureFilter min_filter{Tegra::Texture::TextureFilter::Nearest};
    Tegra::Texture::TextureMipmapFilter mipmap_filter{Tegra::Texture::TextureMipmapFilter::None};
    Tegra::Texture::SamplerReduction reduction_filter{};
    Tegra::Texture::DepthCompareFunc depth_compare_func{};
    bool depth_compare_enabled = false;
    float lod_bias = 0.0f;
    /// Without mipmaps only the first level is read, whatever the descriptor says
    float min_lod = 0.0f;
    float max_lod = 0.25f;
    std::array<float, 4> border_color{};
    std::uint32_t guest_anisotropy = 1; ///< what the guest asks for
    float max_anisotropy = 1.0f;        ///< with the setting of the user
};

} // namespace VideoCommon
