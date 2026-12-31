// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <functional>
#include <type_traits>

#include "common/cityhash.h"
#include "yuzu_video_core/guest_pipeline_state.h"

namespace Vulkan {

struct GraphicsPipelineCacheKey {
    std::array<uint64_t, 6> unique_hashes;
    std::array<std::array<uint32_t, 18>, 5> cbuf_sizes;
    /// Texture and sampler table sizes, zero unless a shader indexes them with runtime handles
    std::array<uint32_t, 2> texture_pool;
    VideoCommon::FixedPipelineState state;

    // Only for the in-memory transition index. Each stage already carries
    // a hash. Collisions and stage permutations are checked by full equality.
    size_t ShaderHash() const noexcept {
        uint64_t stages = 0;
        for (uint64_t hash : unique_hashes) {
            stages ^= hash;
        }
        return static_cast<size_t>((stages * 0x9e3779b97f4a7c15ULL) >> 32);
    }

    size_t Hash() const noexcept {
        return static_cast<size_t>(Common::CityHash64(reinterpret_cast<const char*>(this), Size()));
    }

    bool operator==(const GraphicsPipelineCacheKey& rhs) const noexcept {
        return std::memcmp(&rhs, this, Size()) == 0;
    }

    bool operator!=(const GraphicsPipelineCacheKey& rhs) const noexcept {
        return !operator==(rhs);
    }

    [[nodiscard]] bool EqualsWithoutCbufSizes(const GraphicsPipelineCacheKey& rhs) const noexcept {
        return unique_hashes == rhs.unique_hashes && texture_pool == rhs.texture_pool &&
               std::memcmp(&state, &rhs.state, state.Size()) == 0;
    }

    [[nodiscard]] bool HasNonZeroCbufSizes() const noexcept {
        for (const std::array<uint32_t, 18>& stage : cbuf_sizes) {
            for (const uint32_t s : stage) {
                if (s != 0) {
                    return true;
                }
            }
        }
        return false;
    }

    size_t Size() const noexcept {
        return sizeof(unique_hashes) + sizeof(cbuf_sizes) + sizeof(texture_pool) + state.Size();
    }
};
static_assert(std::has_unique_object_representations_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_copyable_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_constructible_v<GraphicsPipelineCacheKey>);

} // namespace Vulkan

namespace std {
template <>
struct hash<Vulkan::GraphicsPipelineCacheKey> {
    size_t operator()(const Vulkan::GraphicsPipelineCacheKey& k) const noexcept {
        return k.Hash();
    }
};
} // namespace std
