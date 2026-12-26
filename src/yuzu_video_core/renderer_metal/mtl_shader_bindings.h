// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What draws and dispatches share to bind the resources of a shader

#include <array>
#include <type_traits>
#include <utility>

#include <cstdint>
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_metal/mtl_texture_cache.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/textures/texture.h"

namespace Metal {

/// Emits the texture handle of each element of `desc`, laid out the way the
/// shader recompiler describes it: `stride` bytes apart, optionally offset by an
/// index read from a constant buffer, composed with a secondary handle and
/// constant bits. A descriptor with `sources` names one handle per alternative.
/// `bind(bank, count)` returns the bound constant buffer, or nothing when the
/// bank is not enabled.
template <typename Desc, typename Bind, typename Sink>
void ForEachTextureHandle(const Desc& desc, Bind&& bind, bool via_header_index, Sink&& sink) {
    using Tegra::Texture::TexturePair;
    using OptionalBound = std::invoke_result_t<Bind&, uint32_t, uint32_t>;
    const auto emit = [&](const auto& d) {
        const OptionalBound primary = bind(d.cbuf_index, d.count);
        if (!primary) {
            for (uint32_t index = 0; index < d.count; ++index) {
                sink(TexturePair(0u, via_header_index));
            }
            return;
        }
        uint32_t uniform_offset = 0;
        bool checked = false;
        bool invalid = false;
        if constexpr (requires { d.has_index_cbuf; }) {
            if (d.has_index_cbuf) {
                checked = true;
                const OptionalBound index_buffer = bind(d.index_cbuf_index, 1);
                invalid = !index_buffer || index_buffer->size < sizeof(uint32_t) ||
                          d.index_cbuf_offset > index_buffer->size - sizeof(uint32_t);
                if (!invalid) {
                    uniform_offset = index_buffer->Read(d.index_cbuf_offset) << d.index_shift;
                }
            }
        }
        uint32_t secondary = 0;
        if constexpr (requires { d.has_secondary; }) {
            if (d.has_secondary) {
                if (const OptionalBound buffer = bind(d.secondary_cbuf_index, 1)) {
                    secondary = buffer->Read(d.secondary_cbuf_offset);
                }
            }
        }
        uint32_t extra_or = 0;
        if constexpr (requires { d.extra_terms; }) {
            if (!d.extra_terms.empty()) [[unlikely]] {
                for (const Shader::TextureHandleTerm& term : d.extra_terms) {
                    if (term.shift_left >= 32) {
                        continue;
                    }
                    if (const OptionalBound buffer = bind(term.cbuf_index, 1)) {
                        extra_or |= (buffer->Read(term.cbuf_offset) << term.shift_left) & term.mask;
                    }
                }
            }
        }
        for (uint32_t index = 0; index < d.count; ++index) {
            const uint32_t offset = d.cbuf_offset + index * d.stride + uniform_offset;
            if (checked &&
                (invalid || primary->size < sizeof(uint32_t) || offset > primary->size - sizeof(uint32_t))) {
                sink(TexturePair(0u, via_header_index));
                continue;
            }
            sink(TexturePair(
                Tegra::Texture::ComposeTextureHandle(d, primary->Read(offset), secondary, extra_or),
                via_header_index));
        }
    };
    if constexpr (requires { desc.sources; }) {
        if (!desc.sources.empty()) {
            for (const Shader::TextureHandleSource& source : desc.sources) {
                emit(source);
            }
            return;
        }
    }
    emit(desc);
}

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

static_assert(Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS == 6);

/// Packs per-descriptor resolution-scaling bits in the exact order SPIR-V
/// expects in RescalingLayout (matches Vulkan::RescalingPushConstant).
class RescalingMaskBuilder {
public:
    void PushTexture(bool is_rescaled) noexcept {
        if (texture_word < Shader::Backend::SPIRV::NUM_TEXTURE_SCALING_WORDS) {
            if (is_rescaled) {
                words[texture_word] |= texture_bit;
            }
            texture_bit <<= 1u;
            if (texture_bit == 0u) {
                texture_bit = 1u;
                ++texture_word;
            }
        }
    }

    void PushImage(bool is_rescaled) noexcept {
        if (image_word < Shader::Backend::SPIRV::NUM_IMAGE_SCALING_WORDS) {
            if (is_rescaled) {
                words[Shader::Backend::SPIRV::NUM_TEXTURE_SCALING_WORDS + image_word] |= image_bit;
            }
            image_bit <<= 1u;
            if (image_bit == 0u) {
                image_bit = 1u;
                ++image_word;
            }
        }
    }

    [[nodiscard]] const std::array<uint32_t, 6>& Data() const noexcept {
        return words;
    }

private:
    std::array<uint32_t, 6> words{};
    uint32_t texture_word{0};
    uint32_t image_word{0};
    uint32_t texture_bit{1u};
    uint32_t image_bit{1u};
};

} // namespace Metal
