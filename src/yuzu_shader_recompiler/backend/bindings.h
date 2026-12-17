// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/common_types.h"

namespace Shader::Backend {

struct Bindings {
    u32 unified{};
    u32 texture_table{};
    u32 texture_scaling_index{};
    u32 image_scaling_index{};
    /// Sampled textures read their image and sampler slots from the bindless index buffer, at
    /// binding BINDLESS_INDEX_BINDING of the per-draw set 1, and their descriptors from the
    /// arrays of the global set 0. Every other resource moves to set 1.
    bool bindless_textures{};
    /// Next element of the bindless index buffer: the stages take theirs in order
    u32 bindless_index{};
};

/// Binding of the bindless index buffer in the per-draw set. The other per-draw resources follow.
constexpr u32 BINDLESS_INDEX_BINDING = 0;
/// Binding of the sampler array in the global set, after one sampled image array per kind
constexpr u32 BINDLESS_SAMPLER_BINDING = 9;

/// Binding of the global image array a sampled texture of type reads (Shader::TextureType, without
/// the include). VideoCommon::Bindless::KindOf gives the same order.
template <typename TextureType>
[[nodiscard]] constexpr u32 BindlessImageBinding(TextureType type, bool multisample) noexcept {
    switch (type) {
    case TextureType::Color1D:
        return 0;
    case TextureType::ColorArray1D:
        return 1;
    case TextureType::ColorArray2D:
        return multisample ? 8 : 3;
    case TextureType::Color3D:
        return 4;
    case TextureType::ColorCube:
        return 5;
    case TextureType::ColorArrayCube:
        return 6;
    default:
        return multisample ? 7 : 2;
    }
}

} // namespace Shader::Backend
