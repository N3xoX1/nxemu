// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bit>
#include <limits>
#include <unordered_map>

#include "yuzu_common/common_types.h"
#include "yuzu_video_core/texture_cache/hash.h"

namespace Vulkan {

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
    void Observe(u64 shader, u32 mask) {
        if (shader != 0) {
            const auto [it, inserted] = masks.try_emplace(shader, mask);
            const u32 combined = it->second | mask;
            if (inserted || combined != it->second) {
                it->second = combined;
                ++revision;
            }
        }
    }

    u32 Mask(u64 shader) const {
        if (shader == 0) {
            return 0;
        }
        const std::unordered_map<u64, u32, Common::IdentityHash<u64>>::const_iterator it =
            masks.find(shader);
        // Until translation has reported its dependencies, specialize conservatively.
        return it != masks.end() ? it->second : std::numeric_limits<u32>::max();
    }

    /// True once translation has reported the dependencies of the shader
    bool IsKnown(u64 shader) const {
        return shader == 0 || masks.contains(shader);
    }

    u64 Revision() const noexcept { return revision; }

    template <size_t NumBanks>
    static void Normalize(std::array<u32, NumBanks>& sizes, u32 mask) {
        static_assert(NumBanks <= 32);
        for (size_t bank = 0; bank < NumBanks; ++bank) {
            if ((mask & (1U << bank)) == 0) {
                sizes[bank] = 0;
            }
        }
    }

private:
    std::unordered_map<u64, u32, Common::IdentityHash<u64>> masks;
    u64 revision{};
};

// Retain only dependency metadata, never bound sizes or guest addresses. Required banks
// are read on every draw, including enable/disable and size changes with the same shader.
template <size_t NumStages, size_t NumBanks>
class GraphicsCbufSizeState {
public:
    GraphicsCbufSizeState() {
        stage_masks.fill(std::numeric_limits<u32>::max());
        active_stages_mask = (1U << NumStages) - 1U;
    }

    template <typename ReadSize>
    void Refresh(std::array<std::array<u32, NumBanks>, NumStages>& sizes,
                 const std::array<u64, NumStages + 1>& hashes,
                 const CbufSizeDependencies& dependencies, ReadSize&& read_size) {
        static_assert(NumBanks < 32);
        const bool rev_changed = revision != dependencies.Revision();
        if (rev_changed || shader_hashes != hashes) {
            const std::array<u64, NumStages + 1> prev_hashes = shader_hashes;
            shader_hashes = hashes;
            revision = dependencies.Revision();
            u32 new_extra = 0;
            u32 new_active = 0;
            for (size_t stage = 0; stage < NumStages; ++stage) {
                const bool stage_changed =
                    rev_changed || prev_hashes[stage + 1] != hashes[stage + 1] ||
                    (stage == 0 && prev_hashes[0] != hashes[0]);
                if (stage_changed) {
                    const u32 full_mask =
                        dependencies.Mask(hashes[stage + 1]) |
                        (stage == 0 ? dependencies.Mask(hashes[0]) : 0);
                    stage_extra_masks[stage] = full_mask & ~((1U << NumBanks) - 1);
                    const u32 mask = full_mask & ((1U << NumBanks) - 1);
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
        for (u32 active = active_stages_mask; active != 0; active &= active - 1) {
            const size_t stage = static_cast<size_t>(std::countr_zero(active));
            u32 mask = stage_masks[stage];
            while (mask != 0) {
                const int bank = std::countr_zero(mask);
                sizes[stage][bank] = read_size(stage, bank);
                mask &= mask - 1;
            }
        }
    }

    // Dependency bits above the bank range, combined over the current stages.
    u32 ExtraMask() const noexcept { return extra_mask; }

    [[nodiscard]] bool HasActiveCbufSizes() const noexcept { return active_stages_mask != 0; }

private:
    std::array<u64, NumStages + 1> shader_hashes{};
    std::array<u32, NumStages> stage_masks{};
    std::array<u32, NumStages> stage_extra_masks{};
    u32 active_stages_mask{};
    u32 extra_mask{};
    u64 revision{std::numeric_limits<u64>::max()};
};

} // namespace Vulkan
