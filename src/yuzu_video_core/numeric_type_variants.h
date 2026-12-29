// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include <cstdint>
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/surface.h"

namespace VideoCommon {

struct NumericTypeBinding {
    uint32_t view_index{};
    Shader::TextureNumericType expected{};
};

using NumericTypeKey = boost::container::small_vector<Shader::TextureNumericType, 4>;

[[nodiscard]] constexpr Shader::TextureNumericType PixelFormatNumericType(
    VideoCore::Surface::PixelFormat format) noexcept {
    using VideoCore::Surface::PixelFormat;
    switch (format) {
    case PixelFormat::A8B8G8R8_SINT:
    case PixelFormat::R8_SINT:
    case PixelFormat::R16G16B16A16_SINT:
    case PixelFormat::R32G32B32A32_SINT:
    case PixelFormat::R32G32_SINT:
    case PixelFormat::R16_SINT:
    case PixelFormat::R16G16_SINT:
    case PixelFormat::R8G8_SINT:
    case PixelFormat::R32_SINT:
        return Shader::TextureNumericType::SignedInt;
    case PixelFormat::A8B8G8R8_UINT:
    case PixelFormat::A2B10G10R10_UINT:
    case PixelFormat::R8_UINT:
    case PixelFormat::R16G16B16A16_UINT:
    case PixelFormat::R32G32B32A32_UINT:
    case PixelFormat::R16_UINT:
    case PixelFormat::R16G16_UINT:
    case PixelFormat::R8G8_UINT:
    case PixelFormat::R32G32_UINT:
    case PixelFormat::R32_UINT:
        return Shader::TextureNumericType::UnsignedInt;
    default:
        return Shader::TextureNumericType::Float;
    }
}

/// Walks a stage's image descriptors in the exact order views are populated,
/// recording every descriptor whose numeric type was queried from the bound texture.
template <typename StageInfo>
inline void CollectNumericTypeBindings(
    const StageInfo& info, bool skip_direct_textures, uint32_t& view_index,
    boost::container::small_vector_base<NumericTypeBinding>& out) {
    for (const Shader::TextureBufferDescriptor& desc : info.texture_buffer_descriptors) {
        if (desc.sources.empty()) {
            if (desc.numeric_type_from_binding) {
                for (uint32_t i = 0; i < desc.count; ++i) {
                    out.push_back({view_index + i, desc.numeric_type});
                }
            }
            view_index += desc.count;
        } else {
            for (const Shader::TextureHandleSource& source : desc.sources) {
                view_index += source.count;
            }
        }
    }
    for (const Shader::ImageBufferDescriptor& desc : info.image_buffer_descriptors) {
        view_index += desc.count;
    }
    for (const Shader::TextureDescriptor& desc : info.texture_descriptors) {
        if (desc.is_direct) {
            if (!skip_direct_textures) {
                view_index += desc.count;
            }
            continue;
        }
        if (desc.sources.empty()) {
            if (desc.numeric_type_from_binding) {
                for (uint32_t i = 0; i < desc.count; ++i) {
                    out.push_back({view_index + i, desc.numeric_type});
                }
            }
            view_index += desc.count;
        } else {
            for (const Shader::TextureHandleSource& source : desc.sources) {
                view_index += source.count;
            }
        }
    }
    for (const Shader::ImageDescriptor& desc : info.image_descriptors) {
        view_index += desc.count;
    }
}

/// Holds numeric-type variants alongside a primary pipeline without altering pipeline cache keys.
template <typename Pipeline>
struct NumericTypeVariantCache {
    struct Entry {
        NumericTypeKey types;
        std::unique_ptr<Pipeline> pipeline;
    };

    boost::container::small_vector<NumericTypeBinding, 4> bindings;
    std::vector<Entry> variants;
    Pipeline* active{};
    bool is_variant{};
    bool verified_cached_views{};

    template <typename TypeAt>
    [[nodiscard]] bool Matches(TypeAt&& type_at) const noexcept {
        for (const NumericTypeBinding& binding : bindings) {
            if (type_at(binding.view_index, binding.expected) != binding.expected) {
                return false;
            }
        }
        return true;
    }

    template <typename TypeAt>
    [[nodiscard]] NumericTypeKey CurrentKey(TypeAt&& type_at) const {
        NumericTypeKey key;
        key.reserve(bindings.size());
        for (const NumericTypeBinding& binding : bindings) {
            key.push_back(type_at(binding.view_index, binding.expected));
        }
        return key;
    }

    template <typename TypeAt, typename BuildFunc>
    [[nodiscard]] Pipeline* FindOrBuild(TypeAt&& type_at, BuildFunc&& build) {
        NumericTypeKey key = CurrentKey(type_at);
        for (const Entry& entry : variants) {
            if (entry.types == key) {
                return entry.pipeline.get();
            }
        }
        std::unique_ptr<Pipeline> built = build();
        Pipeline* const ptr = built.get();
        variants.push_back({std::move(key), std::move(built)});
        return ptr;
    }
};

} // namespace VideoCommon
