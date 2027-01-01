// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "common/polyfill_ranges.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/shader_environment.h"
#include "yuzu_video_core/shader_cache_index.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/lock_order.h"

namespace Tegra {
class MemoryManager;
}

namespace Tegra::Control {
struct ChannelState;
}

namespace VideoCommon::IR {
struct DrawBlocks;
}

namespace VideoCommon {

class GenericEnvironment;

class ShaderCache : public VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
    static constexpr size_t NUM_PROGRAMS = 6;

public:
    /// The stages come from these blocks, set by the rasterizer.
    const VideoCommon::IR::DrawBlocks* ir_draw{};

    /// @brief Removes shaders inside a given region
    /// @note Checks for ranges
    /// @param addr Start address of the invalidation
    /// @param size Number of bytes of the invalidation
    void InvalidateRegion(DAddr addr, size_t size);

    /// @brief Invalidates several ranges while holding the lock once and flushing removals once.
    void InvalidateRegions(std::span<const std::pair<DAddr, size_t>> sequences);

    /// @brief Unmarks a memory region as cached and marks it for removal
    /// @param addr Start address of the CPU write operation
    /// @param size Number of bytes of the CPU write operation
    void OnCacheInvalidation(DAddr addr, size_t size);

    /// @brief Flushes delayed removal operations
    void SyncGuestHost();

protected:
    struct GraphicsEnvironments {
        std::array<GraphicsEnvironment, NUM_PROGRAMS> envs;
        std::array<Shader::Environment*, NUM_PROGRAMS> env_ptrs{};

        std::span<Shader::Environment* const> Span() const noexcept {
            return std::span(env_ptrs.begin(), std::ranges::find(env_ptrs, nullptr));
        }
    };

    explicit ShaderCache(Tegra::MaxwellDeviceMemoryManager& device_memory);

    /// @brief Update the hashes and information of shader stages
    /// @param unique_hashes Shader hashes to store into when a stage is enabled
    /// @return True no success, false on error
    bool RefreshStages(std::array<uint64_t, NUM_PROGRAMS>& unique_hashes);

    /// @brief Returns information about the current compute shader
    /// @return Shared pointer to a valid shader, nullptr on error
    std::shared_ptr<const ShaderInfo> ComputeShader(const VideoCommon::IR::ComputeCommand& command);

    /// @brief Collect the current graphics environments
    void GetGraphicsEnvironments(GraphicsEnvironments& result,
                                 const std::array<uint64_t, NUM_PROGRAMS>& unique_hashes);

    std::array<std::shared_ptr<const ShaderInfo>, NUM_PROGRAMS> shader_infos{};
    /// A stage before the fragment one writes guest memory. Such a draw makes data the next draws
    /// read, like the arguments of an indirect draw, so it must not be skipped while its pipeline
    /// compiles. Fragment writes belong to the image the skipped draw leaves out.
    bool geometry_stages_write_memory{};
    /// Where the code of each stage RefreshStages looked up is
    std::array<IR::ProgramSource, NUM_PROGRAMS> stage_sources{};
    /// Channel the stages were looked up for: its Shaders flag knows nothing of the others
    const VideoCommon::IR::GraphicsState* stage_engine{};
    bool last_shaders_valid = false;
    /// Set when shaders are removed so the next draw looks up the stages again
    std::atomic<bool> shader_infos_stale{false};

private:
    /// @return Shared pointer to a valid shader, nullptr when none starts at the address
    std::shared_ptr<const ShaderInfo> TryGet(DAddr addr) const;
    std::shared_ptr<const ShaderInfo> Register(ShaderInfo data, DAddr addr);
    // Both require invalidation_mutex.
    void InvalidatePagesInRegion(DAddr addr, size_t size);
    void RemovePendingShaders();
    std::shared_ptr<const ShaderInfo> MakeShaderInfo(GenericEnvironment& env, DAddr cpu_addr);

    static constexpr uint64_t SHADER_REGION_BITS = 20; // 1 MiB coarse lock-free filter
    static constexpr size_t SHADER_REGION_WORDS = 256; // 16384 buckets (16 GiB AS)
    static constexpr size_t SHADER_REGION_MASK = SHADER_REGION_WORDS * 64 - 1;

    [[nodiscard]] bool MayContainShaders(DAddr addr, size_t size) const noexcept {
        if (size == 0) {
            return false;
        }
        const uint64_t first = addr >> SHADER_REGION_BITS;
        const uint64_t last = (addr + size - 1) >> SHADER_REGION_BITS;
        if (last - first >= SHADER_REGION_WORDS * 64) {
            return true;
        }
        for (uint64_t bucket = first; bucket <= last; ++bucket) {
            const size_t idx = static_cast<size_t>(bucket & SHADER_REGION_MASK);
            if ((registered_regions[idx >> 6].load(std::memory_order_acquire) &
                 (uint64_t{1} << (idx & 63))) != 0) {
                return true;
            }
        }
        return false;
    }

    Tegra::MaxwellDeviceMemoryManager& device_memory;

    std::array<std::atomic<uint64_t>, SHADER_REGION_WORDS> registered_regions{};

    mutable Common::NamedMutex lookup_mutex{"shader lookup"};
    Common::NamedMutex invalidation_mutex{"shader invalidation"};

    ShaderCacheIndex shader_index;
    /// Whether shader_index.HasPending() for threads without invalidation_mutex
    std::atomic<bool> has_pending_removals{};
};

} // namespace VideoCommon
