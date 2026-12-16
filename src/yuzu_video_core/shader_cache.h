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

#include "yuzu_common/common_types.h"
#include "yuzu_common/polyfill_ranges.h"
#include "yuzu_video_core/control/channel_state_cache.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/shader_environment.h"
#include "yuzu_video_core/ir/program_table.h"

namespace Tegra {
class MemoryManager;
}

namespace Tegra::Control {
struct ChannelState;
}

namespace VideoCommon {

class GenericEnvironment;

struct ShaderInfo {
    u64 unique_hash{};
    size_t size_bytes{};
    std::shared_ptr<const std::vector<u64>> code;
    /// Vertex B programs: the attribute types the draw key keeps (DeclaredInputTypeMask), made once
    /// here so each draw masks with one AND; all bits for other stages, which masks nothing
    u64 vertex_input_type_mask{~0ULL};
};

class ShaderCache : public VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
    static constexpr u64 YUZU_PAGEBITS = 14;
    static constexpr u64 YUZU_PAGESIZE = u64(1) << YUZU_PAGEBITS;

    static constexpr size_t NUM_PROGRAMS = 6;

    struct Entry {
        VAddr addr_start;
        VAddr addr_end;
        ShaderInfo* data;

        bool is_memory_marked = true;

        bool Overlaps(VAddr start, VAddr end) const noexcept {
            return start < addr_end && addr_start < end;
        }
    };

public:
#ifdef NXEMU_GPU_IR
    /// Programs block of the direct draw being recorded, set by the rasterizer with
    /// NXEMU_GPU_IR_USE: the stages come from it instead of the registers
    const VideoCommon::IR::ProgramsBlock* ir_programs{};
    /// Where the programs the block names are
    const VideoCommon::IR::ProgramTable* ir_program_table{};
#endif

    /// @brief Removes shaders inside a given region
    /// @note Checks for ranges
    /// @param addr Start address of the invalidation
    /// @param size Number of bytes of the invalidation
    void InvalidateRegion(VAddr addr, size_t size);

    /// @brief Invalidates several ranges while holding the lock once and flushing removals once.
    void InvalidateRegions(std::span<const std::pair<DAddr, size_t>> sequences);

    /// @brief Unmarks a memory region as cached and marks it for removal
    /// @param addr Start address of the CPU write operation
    /// @param size Number of bytes of the CPU write operation
    void OnCacheInvalidation(VAddr addr, size_t size);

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
    bool RefreshStages(std::array<u64, NUM_PROGRAMS>& unique_hashes);

    /// @brief Returns information about the current compute shader
    /// @return Pointer to a valid shader, nullptr on error
    const ShaderInfo* ComputeShader();

    /// @brief Collect the current graphics environments
    void GetGraphicsEnvironments(GraphicsEnvironments& result,
                                 const std::array<u64, NUM_PROGRAMS>& unique_hashes);

    std::array<const ShaderInfo*, NUM_PROGRAMS> shader_infos{};
    /// Where the code of each stage RefreshStages looked up is
    std::array<IR::ProgramSource, NUM_PROGRAMS> stage_sources{};
    /// Channel and code region register the stages were looked up with
    const Tegra::Engines::Maxwell3D* stage_engine{};
    GPUVAddr stage_region{};
    /// Rasterization state the stages were looked up with: the fragment stage is off without it
    bool stage_rasterize = false;

    /// True when the stages RefreshStages looked up still apply to the current channel and
    /// registers: rasterization has no Shaders dirty flag of its own, and Metal does not mark
    /// Shaders dirty on channel switch
    [[nodiscard]] bool StagesMatchRegisters() const {
        return maxwell3d == stage_engine &&
               maxwell3d->regs.program_region.Address() == stage_region &&
               (maxwell3d->regs.rasterize_enable != 0) == stage_rasterize;
    }
    bool last_shaders_valid = false;
    /// Set when shaders are removed: shader_infos may point to freed shaders
    std::atomic<bool> shader_infos_stale{false};

private:
    /// @brief Tries to obtain a cached shader starting in a given address
    /// @note Doesn't check for ranges, the given address has to be the start of the shader
    /// @param addr Start address of the shader, this doesn't cache for region
    /// @return Pointer to a valid shader, nullptr when nothing is found
    ShaderInfo* TryGet(VAddr addr) const;

    /// @brief Register in the cache a given entry
    /// @param data Shader to store in the cache
    /// @param addr Start address of the shader that will be registered
    /// @param size Size in bytes of the shader
    void Register(std::unique_ptr<ShaderInfo> data, VAddr addr, size_t size);

    /// @brief Invalidate pages in a given region
    /// @pre invalidation_mutex is locked
    void InvalidatePagesInRegion(VAddr addr, size_t size);

    /// @brief Remove shaders marked for deletion
    /// @pre invalidation_mutex is locked
    void RemovePendingShaders();

    /// @brief Invalidates entries in a given range for the passed page
    /// @param entries         Vector of entries in the page, it will be modified on overlaps
    /// @param addr            Start address of the invalidation
    /// @param addr_end        Non-inclusive end address of the invalidation
    /// @pre invalidation_mutex is locked
    void InvalidatePageEntries(std::vector<Entry*>& entries, VAddr addr, VAddr addr_end);

    /// @brief Removes all references to an entry in the invalidation cache
    /// @param entry Entry to remove from the invalidation cache
    /// @pre invalidation_mutex is locked
    void RemoveEntryFromInvalidationCache(const Entry* entry);

    /// @brief Unmarks an entry from the rasterizer cache
    /// @param entry Entry to unmark from memory
    void UnmarkMemory(Entry* entry);

    /// @brief Removes a vector of shaders from a list
    /// @param removed_shaders Shaders to be removed from the storage
    /// @pre invalidation_mutex is locked
    /// @pre lookup_mutex is locked
    void RemoveShadersFromStorage(std::span<ShaderInfo*> removed_shaders);

    /// @brief Creates a new entry in the lookup cache and returns its pointer
    /// @pre lookup_mutex is locked
    Entry* NewEntry(VAddr addr, VAddr addr_end, ShaderInfo* data);

    /// @brief Create a new shader entry and register it
    const ShaderInfo* MakeShaderInfo(GenericEnvironment& env, VAddr cpu_addr);

    static constexpr u64 SHADER_REGION_BITS = 20; // 1 MiB coarse lock-free filter
    static constexpr size_t SHADER_REGION_WORDS = 256; // 16384 buckets (16 GiB AS)
    static constexpr size_t SHADER_REGION_MASK = SHADER_REGION_WORDS * 64 - 1;

    [[nodiscard]] bool MayContainShaders(VAddr addr, size_t size) const noexcept {
        if (size == 0) {
            return false;
        }
        const u64 first = addr >> SHADER_REGION_BITS;
        const u64 last = (addr + size - 1) >> SHADER_REGION_BITS;
        if (last - first >= SHADER_REGION_WORDS * 64) {
            return true;
        }
        for (u64 bucket = first; bucket <= last; ++bucket) {
            const size_t idx = static_cast<size_t>(bucket & SHADER_REGION_MASK);
            if ((registered_regions[idx >> 6].load(std::memory_order_acquire) &
                 (u64{1} << (idx & 63))) != 0) {
                return true;
            }
        }
        return false;
    }

    Tegra::MaxwellDeviceMemoryManager& device_memory;

    std::array<std::atomic<u64>, SHADER_REGION_WORDS> registered_regions{};

    mutable std::mutex lookup_mutex;
    std::mutex invalidation_mutex;

    std::unordered_map<u64, std::unique_ptr<Entry>> lookup_cache;
    std::unordered_map<u64, std::vector<Entry*>> invalidation_cache;
    std::vector<std::unique_ptr<ShaderInfo>> storage;
    std::vector<Entry*> marked_for_removal;
};

} // namespace VideoCommon
