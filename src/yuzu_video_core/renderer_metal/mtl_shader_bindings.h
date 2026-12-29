// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What draws and dispatches share to bind the resources of a shader

#include <cstdint>
#include <array>
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_metal/mtl_texture_cache.h"
#include "yuzu_video_core/shader_resources.h"
#include "yuzu_video_core/surface.h"

namespace Metal {

using VideoCommon::Bindings::ForEachTextureHandle;
using VideoCommon::Bindings::RescalingMasks;

/// A *storage* texel buffer decodes through the format the shader declared, not
/// the view's - guests routinely declare an image as R32_UINT over bytes
/// written as something else. Sampled texel buffers keep the view's.
[[nodiscard]] inline VideoCore::Surface::PixelFormat
TexelBufferFormat(VideoCore::Surface::PixelFormat view_format, bool is_image,
                  Shader::ImageFormat declared) {
    if (!is_image) {
        return view_format;
    }
    using VideoCore::Surface::PixelFormat;
    switch (declared) {
    case Shader::ImageFormat::Typeless:
        return view_format;
    case Shader::ImageFormat::R8_UINT:
        return PixelFormat::R8_UINT;
    case Shader::ImageFormat::R8_SINT:
        return PixelFormat::R8_SINT;
    case Shader::ImageFormat::R16_UINT:
        return PixelFormat::R16_UINT;
    case Shader::ImageFormat::R16_SINT:
        return PixelFormat::R16_SINT;
    case Shader::ImageFormat::R32_UINT:
        return PixelFormat::R32_UINT;
    case Shader::ImageFormat::R32G32_UINT:
        return PixelFormat::R32G32_UINT;
    case Shader::ImageFormat::R32G32B32A32_UINT:
        return PixelFormat::R32G32B32A32_UINT;
    }
    return view_format;
}

/// The sampler variant that is legal against this texture. Metal defines
/// neither linear filtering of an integer texture nor a comparison sampler on a
/// colour one, and it does not reject them either.
[[nodiscard]] inline MTL::SamplerState* SamplerFor(const Sampler& sampler, const ImageView& view) {
    if (view.IsIntegerFormat()) [[unlikely]] {
        if (sampler.HasLinearFiltering()) {
            return sampler.HandleWithNearestFilter();
        }
        if (sampler.HasDepthComparison() && VideoCore::Surface::GetFormatType(view.format) ==
                                                VideoCore::Surface::SurfaceType::ColorTexture) {
            return sampler.HandleWithoutDepthComparison();
        }
    }
    if (sampler.HasAddedAnisotropy() && !view.SupportsAnisotropy()) {
        return sampler.HandleWithDefaultAnisotropy();
    }
    return sampler.Handle();
}

} // namespace Metal
