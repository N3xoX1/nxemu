// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <unordered_map>

#include "yuzu_video_core/shader_environment.h"
#include <cstdint>
#include "yuzu_video_core/texture_cache/hash.h"

namespace VideoCommon {

template <typename Key, typename Cache, typename Unreplaced>
typename Cache::mapped_type FindUnreplacedPipelineAlias(const Key& key, const Cache& cache,
                                                        const Unreplaced& unreplaced) {
    if (!unreplaced.contains(key)) return {};
    const typename Cache::const_iterator it = cache.find(key);
    return it != cache.end() ? it->second : typename Cache::mapped_type{};
}

// Publish metadata only for an alias of this exact pipeline. A pre-existing
// different pipeline must never inherit replacement-free HLE eligibility.
template <typename Key, typename Pipeline, typename Cache, typename Unreplaced>
bool PublishNormalizedPipelineAlias(const Key& source, const Key& normalized,
                                    const Pipeline& pipeline, Cache& cache,
                                    Unreplaced& unreplaced) {
    if (source == normalized) return false;
    const auto [it, inserted] = cache.try_emplace(normalized, pipeline);
    if (it->second == pipeline && unreplaced.contains(source)) {
        unreplaced.insert(normalized);
    }
    return inserted;
}

// Updated by the GPU thread and disk-cache reader, never by pipeline worker jobs.
class CbufSizeDependencies {
public:
    void Observe(uint64_t shader, uint32_t mask) {
        if (shader != 0) {
            const auto [it, inserted] = masks.try_emplace(shader, mask);
            const uint32_t combined = it->second | mask;
            if (inserted || combined != it->second) {
                it->second = combined;
                ++revision;
            }
        }
    }

    uint32_t Mask(uint64_t shader) const {
        if (shader == 0) {
            return 0;
        }
        const std::unordered_map<uint64_t, uint32_t, Common::IdentityHash<uint64_t>>::const_iterator it =
            masks.find(shader);
        // Until translation has reported its dependencies, specialize conservatively.
        return it != masks.end() ? it->second : std::numeric_limits<uint32_t>::max();
    }

    /// True once translation has reported the dependencies of the shader
    bool IsKnown(uint64_t shader) const {
        return shader == 0 || masks.contains(shader);
    }

    uint64_t Revision() const noexcept { return revision; }

    template <size_t NumBanks>
    static void Normalize(std::array<uint32_t, NumBanks>& sizes, uint32_t mask) {
        static_assert(NumBanks <= 32);
        for (size_t bank = 0; bank < NumBanks; ++bank) {
            if ((mask & (1U << bank)) == 0) {
                sizes[bank] = 0;
            }
        }
    }

    /// True when the dependencies of a shader of the graphics key are not known yet
    template <typename GraphicsKey>
    bool HasUnknown(const GraphicsKey& key) const {
        return std::ranges::any_of(key.unique_hashes,
                                   [this](uint64_t hash) { return !IsKnown(hash); });
    }

    /// Clears the sizes that no shader of the graphics key depends on
    template <typename GraphicsKey>
    void NormalizeGraphics(GraphicsKey& key) const {
        uint32_t all{};
        for (size_t stage = 0; stage < key.cbuf_sizes.size(); ++stage) {
            const uint32_t mask =
                Mask(key.unique_hashes[stage + 1]) | (stage == 0 ? Mask(key.unique_hashes[0]) : 0);
            Normalize(key.cbuf_sizes[stage], mask);
            all |= mask;
        }
        if ((all & TEXTURE_POOL_SIZE_BIT) == 0) {
            key.texture_pool = {};
        }
    }

    /// Clears all the sizes of a graphics key, to find it before its dependencies are known
    template <typename GraphicsKey>
    static void ClearGraphicsSizes(GraphicsKey& key) {
        for (std::array<uint32_t, 18>& sizes : key.cbuf_sizes) {
            sizes.fill(0);
        }
        key.texture_pool = {};
    }

private:
    std::unordered_map<uint64_t, uint32_t, Common::IdentityHash<uint64_t>> masks;
    uint64_t revision{};
};

// Retain only dependency metadata, never bound sizes or guest addresses. Required banks
// are read on every draw, including enable/disable and size changes with the same shader.
template <size_t NumStages, size_t NumBanks>
class GraphicsCbufSizeState {
public:
    GraphicsCbufSizeState() {
        stage_masks.fill(std::numeric_limits<uint32_t>::max());
        active_stages_mask = (1U << NumStages) - 1U;
    }

    template <typename ReadSize>
    void Refresh(std::array<std::array<uint32_t, NumBanks>, NumStages>& sizes,
                 const std::array<uint64_t, NumStages + 1>& hashes,
                 const CbufSizeDependencies& dependencies, ReadSize&& read_size) {
        static_assert(NumBanks < 32);
        const bool rev_changed = revision != dependencies.Revision();
        if (rev_changed || shader_hashes != hashes) {
            const std::array<uint64_t, NumStages + 1> prev_hashes = shader_hashes;
            shader_hashes = hashes;
            revision = dependencies.Revision();
            uint32_t new_extra = 0;
            uint32_t new_active = 0;
            for (size_t stage = 0; stage < NumStages; ++stage) {
                const bool stage_changed =
                    rev_changed || prev_hashes[stage + 1] != hashes[stage + 1] ||
                    (stage == 0 && prev_hashes[0] != hashes[0]);
                if (stage_changed) {
                    const uint32_t full_mask =
                        dependencies.Mask(hashes[stage + 1]) |
                        (stage == 0 ? dependencies.Mask(hashes[0]) : 0);
                    stage_extra_masks[stage] = full_mask & ~((1U << NumBanks) - 1);
                    const uint32_t mask = full_mask & ((1U << NumBanks) - 1);
                    if (mask != stage_masks[stage]) {
                        sizes[stage].fill(0);
                        stage_masks[stage] = mask;
                    }
                }
                new_extra |= stage_extra_masks[stage];
                if (stage_masks[stage] != 0) {
                    new_active |= 1U << stage;
                }
            }
            extra_mask = new_extra;
            active_stages_mask = new_active;
        }
        for (uint32_t active = active_stages_mask; active != 0; active &= active - 1) {
            const size_t stage = static_cast<size_t>(std::countr_zero(active));
            uint32_t mask = stage_masks[stage];
            while (mask != 0) {
                const int bank = std::countr_zero(mask);
                sizes[stage][bank] = read_size(stage, bank);
                mask &= mask - 1;
            }
        }
    }

    /// Refreshes the sizes of a graphics key that the shaders of the current draw depend on
    template <typename GraphicsKey, typename GraphicsState, typename ResourceTables>
    void RefreshKey(GraphicsKey& key, const CbufSizeDependencies& dependencies,
                    const GraphicsState& graphics, const ResourceTables& tables) {
        Refresh(key.cbuf_sizes, key.unique_hashes, dependencies, [&](size_t stage, size_t bank) {
            const VideoCommon::IR::ConstantBuffer& buffer =
                graphics.constant_buffers[stage][bank];
            return buffer.enabled ? static_cast<uint32_t>(buffer.size) : 0U;
        });
        key.texture_pool = {};
        if ((ExtraMask() & TEXTURE_POOL_SIZE_BIT) != 0) {
            const Shader::TexturePoolInfo pool = GraphicsTexturePoolInfo(tables);
            key.texture_pool = {pool.num_textures, pool.linked_samplers ? 0U : pool.num_samplers};
        }
    }

    // Dependency bits above the bank range, combined over the current stages.
    uint32_t ExtraMask() const noexcept { return extra_mask; }

    [[nodiscard]] bool HasActiveCbufSizes() const noexcept { return active_stages_mask != 0; }

private:
    std::array<uint64_t, NumStages + 1> shader_hashes{};
    std::array<uint32_t, NumStages> stage_masks{};
    std::array<uint32_t, NumStages> stage_extra_masks{};
    uint32_t active_stages_mask{};
    uint32_t extra_mask{};
    uint64_t revision{std::numeric_limits<uint64_t>::max()};
};

} // namespace VideoCommon
