// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <functional>
#include <vector>

#include "common/asserts.h"
#include "module_common/log.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/ir/graphics_state.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/shader_cache.h"
#include "yuzu_video_core/shader_environment.h"
#include "yuzu_video_core/shader_memory_writes.h"
#include "yuzu_video_core/stage_translation.h"
#include "yuzu_video_core/ir/draw_blocks.h"

namespace VideoCommon {

void ShaderCache::InvalidateRegion(DAddr addr, size_t size) {
    if (!MayContainShaders(addr, size)) {
        return;
    }
    std::scoped_lock lock{invalidation_mutex};
    InvalidatePagesInRegion(addr, size);
    RemovePendingShaders();
}

void ShaderCache::InvalidateRegions(std::span<const std::pair<DAddr, size_t>> sequences) {
    if (sequences.empty()) {
        return;
    }
    std::scoped_lock lock{invalidation_mutex};
    for (const auto& [addr, size] : sequences) {
        if (MayContainShaders(addr, size)) {
            InvalidatePagesInRegion(addr, size);
        }
    }
    RemovePendingShaders();
}

void ShaderCache::OnCacheInvalidation(DAddr addr, size_t size) {
    if (!MayContainShaders(addr, size)) {
        return;
    }
    std::scoped_lock lock{invalidation_mutex};
    InvalidatePagesInRegion(addr, size);
    has_pending_removals.store(shader_index.HasPending(), std::memory_order_release);
}

void ShaderCache::SyncGuestHost() {
    // Called for every draw that follows a constant buffer update
    if (!has_pending_removals.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{invalidation_mutex};
    RemovePendingShaders();
}

ShaderCache::ShaderCache(Tegra::MaxwellDeviceMemoryManager& device_memory_)
    : device_memory{device_memory_} {}

bool ShaderCache::RefreshStages(std::array<uint64_t, 6>& unique_hashes) {
    VideoCommon::IR::DirtyState::Flags& dirty{graphics->dirty.flags};
    // Removed shaders drop out of the cache: look the stages up again on the next draw
    const bool stale = shader_infos_stale.load(std::memory_order_relaxed) &&
                       shader_infos_stale.exchange(false, std::memory_order_acquire);
    if (!dirty[VideoCommon::Dirty::Shaders] && !stale && stage_engine == graphics) {
        return last_shaders_valid;
    }
    dirty[VideoCommon::Dirty::Shaders] = false;

    // Where each stage's program is and the enabled stages, tracked apart so an enabled stage
    // with address 0, such as VertexB, is still resolved and rejected
    using StageSources = std::array<IR::ProgramSource, NUM_PROGRAMS>;
    StageSources sources{};
    uint8_t enabled_mask{0};
    const IR::ProgramsBlock& block = *ir_draw->programs;
    for (size_t index = 0; index < NUM_PROGRAMS; ++index) {
        if (block.programs[index] != 0) {
            enabled_mask |= static_cast<uint8_t>(1U << index);
            sources[index] = ir_draw->program_table->Source(block.programs[index]);
        }
    }
    stage_engine = graphics;
    stage_sources = sources;
    for (size_t index = 0; index < NUM_PROGRAMS; ++index) {
        if ((enabled_mask & (1U << index)) == 0) {
            shader_infos[index].reset();
            unique_hashes[index] = 0;
            continue;
        }
        const VideoCommon::IR::ProgramSlot program{static_cast<VideoCommon::IR::ProgramSlot>(index)};
        const GPUVAddr base_addr{sources[index].code_base};
        const GPUVAddr shader_addr{sources[index].address};
        const uint32_t start_address{static_cast<uint32_t>(shader_addr - base_addr)};
        const std::optional<DAddr> cpu_shader_addr{gpu_memory->GpuToCpuAddress(shader_addr)};
        if (!cpu_shader_addr) {
            LOG_ERROR(HW_GPU, "Invalid GPU address for shader 0x{:016x}", shader_addr);
            shader_infos[index].reset();
            unique_hashes[index] = 0;
            last_shaders_valid = false;
            return false;
        }
        std::shared_ptr<const ShaderInfo> shader_info{TryGet(*cpu_shader_addr)};
        if (!shader_info) {
            GraphicsEnvironment env{*graphics, *gpu_memory, program, *ir_draw, base_addr, start_address};
            shader_info = MakeShaderInfo(env, *cpu_shader_addr);
            if (!shader_info) {
                shader_infos[index].reset();
                unique_hashes[index] = 0;
                last_shaders_valid = false;
                return false;
            }
        }
        unique_hashes[index] = shader_info->unique_hash;
        shader_infos[index] = std::move(shader_info);
    }
    geometry_stages_write_memory = false;
    for (size_t index = 0; index < static_cast<size_t>(VideoCommon::IR::ProgramSlot::Fragment); ++index) {
        geometry_stages_write_memory |=
            shader_infos[index] && shader_infos[index]->writes_memory;
    }
    last_shaders_valid = true;
    return true;
}

std::shared_ptr<const ShaderInfo> ShaderCache::ComputeShader(
    const VideoCommon::IR::ComputeCommand& qmd) {
    const GPUVAddr program_base{qmd.program_base};
    const GPUVAddr shader_addr{program_base + qmd.program_start};
    const std::optional<DAddr> cpu_shader_addr{gpu_memory->GpuToCpuAddress(shader_addr)};
    if (!cpu_shader_addr) {
        LOG_ERROR(HW_GPU, "Invalid GPU address for shader 0x{:016x}", shader_addr);
        return nullptr;
    }
    if (std::shared_ptr<const ShaderInfo> shader = TryGet(*cpu_shader_addr)) {
        return shader;
    }
    ComputeEnvironment env{qmd, *gpu_memory, program_base, qmd.program_start};
    return MakeShaderInfo(env, *cpu_shader_addr);
}

void ShaderCache::GetGraphicsEnvironments(GraphicsEnvironments& result,
                                          const std::array<uint64_t, NUM_PROGRAMS>& unique_hashes) {
    size_t env_index{};
    for (size_t index = 0; index < NUM_PROGRAMS; ++index) {
        if (unique_hashes[index] == 0) {
            continue;
        }
        const VideoCommon::IR::ProgramSlot program{static_cast<VideoCommon::IR::ProgramSlot>(index)};
        GraphicsEnvironment& env{result.envs[index]};
        // Looked up by RefreshStages from the draw's programs block
        const GPUVAddr base_addr{stage_sources[index].code_base};
        const uint32_t start_address{static_cast<uint32_t>(stage_sources[index].address - base_addr)};
        env = GraphicsEnvironment{*graphics, *gpu_memory, program, *ir_draw, base_addr, start_address,
                                  shader_infos[index]->code, shader_infos[index]->size_bytes};
        result.env_ptrs[env_index++] = &env;
    }
}

std::shared_ptr<const ShaderInfo> ShaderCache::TryGet(DAddr addr) const {
    std::scoped_lock lock{lookup_mutex};
    return shader_index.Snapshot(addr);
}

std::shared_ptr<const ShaderInfo> ShaderCache::Register(ShaderInfo data, DAddr addr) {
    std::scoped_lock lock{invalidation_mutex, lookup_mutex};
    if (std::shared_ptr<const ShaderInfo> existing = shader_index.Snapshot(addr)) {
        return existing;
    }
    const size_t size = data.size_bytes;
    const DAddr addr_end = addr + size;
    // Publish coarse region bits before registering the range with device_memory so any
    // concurrent invalidation observes MayContainShaders() == true and waits on invalidation_mutex.
    if (size != 0) {
        const uint64_t first_bucket = addr >> SHADER_REGION_BITS;
        const uint64_t last_bucket = (addr_end - 1) >> SHADER_REGION_BITS;
        for (uint64_t bucket = first_bucket; bucket <= last_bucket; ++bucket) {
            const size_t idx = static_cast<size_t>(bucket & SHADER_REGION_MASK);
            registered_regions[idx >> 6].fetch_or(uint64_t{1} << (idx & 63),
                                                  std::memory_order_release);
        }
    }
    // Before the entry is visible, so an invalidation never skips its pages
    device_memory.RegisterFlushCacheRegion(addr, size, VideoCommon::CacheType::ShaderCache);
    const bool inserted = shader_index.Insert(addr, std::move(data)).second;
    ASSERT(inserted);
    device_memory.UpdatePagesCachedCount(addr, size, 1);
    return shader_index.Snapshot(addr);
}

void ShaderCache::InvalidatePagesInRegion(DAddr addr, size_t size) {
    shader_index.Invalidate(addr, size, [this](DAddr start, size_t length) {
        device_memory.UpdatePagesCachedCount(start, length, -1);
    });
}

void ShaderCache::RemovePendingShaders() {
    if (!shader_index.HasPending()) {
        return;
    }
    // Freed after the lock
    std::vector<std::shared_ptr<const ShaderInfo>> removed;
    std::scoped_lock lock{lookup_mutex};
    removed = shader_index.RemovePending();
    has_pending_removals.store(false, std::memory_order_release);
    shader_infos_stale.store(true, std::memory_order_release);
}

std::shared_ptr<const ShaderInfo> ShaderCache::MakeShaderInfo(GenericEnvironment& env, DAddr cpu_addr) try {
    ShaderInfo info{};
    if (const std::optional<uint64_t> cached_hash{env.Analyze()}) {
        info.unique_hash = *cached_hash;
        info.size_bytes = env.CachedSizeBytes();
        info.code = env.ShareAnalyzedCode();
    } else {
        // Slow path, not really hit on commercial games
        // Build a control flow graph to get the real shader size
        ShaderPools pools;
        ReadProgramCode(pools, env, env.StartAddress());
        info.unique_hash = env.CalculateHash();
        info.size_bytes = env.ReadSizeBytes();
        info.code = env.ShareCachedCode(info.size_bytes);
    }
    if (env.ShaderStage() == Shader::Stage::VertexB) {
        info.vertex_input_type_mask = DeclaredInputTypeMask(env.SPH());
    }
    if (env.ShaderStage() != Shader::Stage::Compute) {
        constexpr size_t HEADER_WORDS{sizeof(Shader::ProgramHeader) / sizeof(uint64_t)};
        const std::span<const uint64_t> code{*info.code};
        info.writes_memory =
            code.size() > HEADER_WORDS &&
            WritesGuestMemory(code.subspan(HEADER_WORDS),
                              env.StartAddress() + static_cast<uint32_t>(sizeof(Shader::ProgramHeader)));
    }
    return Register(std::move(info), cpu_addr);
} catch (const Shader::Exception& exception) {
    LOG_DEBUG(HW_GPU, "Could not analyze shader at 0x{:x}: {}", cpu_addr, exception.what());
    return nullptr;
}

} // namespace VideoCommon
