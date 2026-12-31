// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <vector>

#include "common/asserts.h"
#include "common/cityhash.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ampere/trap_guards.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/control/channel_state.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/host1x/gpu_device_memory_manager.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/shader_cache.h"
#include "yuzu_video_core/shader_environment.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/switch2.h"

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
}

void ShaderCache::SyncGuestHost() {
    std::scoped_lock lock{invalidation_mutex};
    RemovePendingShaders();
}

ShaderCache::ShaderCache(Tegra::MaxwellDeviceMemoryManager& device_memory_)
    : device_memory{device_memory_} {}

static Shader::Stage StageOf(const IR::ProgramsBlock& block, uint8_t enabled_mask,
                             Tegra::Engines::Maxwell3D::Regs::ShaderType program) {
    using ShaderType = Tegra::Engines::Maxwell3D::Regs::ShaderType;
    if (block.IsMesh() && (program == ShaderType::VertexB || program == ShaderType::Tessellation)) {
        const bool has_task = (enabled_mask & (1U << static_cast<uint32_t>(ShaderType::Tessellation))) != 0;
        return program == ShaderType::VertexB && has_task ? Shader::Stage::Task : Shader::Stage::Mesh;
    }
    switch (program) {
    case ShaderType::VertexA:
        return Shader::Stage::VertexA;
    case ShaderType::VertexB:
        return Shader::Stage::VertexB;
    case ShaderType::TessellationInit:
        return Shader::Stage::TessellationControl;
    case ShaderType::Tessellation:
        return Shader::Stage::TessellationEval;
    case ShaderType::Geometry:
        return Shader::Stage::Geometry;
    default:
        return Shader::Stage::Fragment;
    }
}

// Task and mesh programs are translated with the mesh registers and the header of the pass-through
// geometry program (per-primitive outputs), so pipelines are keyed by them too.
uint64_t ShaderCache::MeshStateHash(const IR::ProgramsBlock& block) const {
    constexpr size_t HEADER_WORDS = sizeof(Shader::ProgramHeader) / sizeof(uint32_t);
    constexpr size_t GEOMETRY = static_cast<size_t>(Tegra::Engines::Maxwell3D::Regs::ShaderType::Geometry);
    std::array<uint32_t, 3 + HEADER_WORDS> state{block.mesh[1], block.mesh[2], block.mesh[3]};
    if (block.programs[GEOMETRY] != 0) {
        gpu_memory->ReadBlockUnsafe(stage_sources[GEOMETRY].address, state.data() + 3,
                                    HEADER_WORDS * sizeof(uint32_t));
    }
    return Common::CityHash64(reinterpret_cast<const char*>(state.data()), sizeof(state)) | 1;
}

bool ShaderCache::RefreshStages(std::array<uint64_t, 6>& unique_hashes) {
    Tegra::Engines::Maxwell3D::DirtyState::Flags& dirty{maxwell3d->dirty.flags};
    // Removed shaders are freed: the stages that used them must be looked up again
    const bool stale = shader_infos_stale.load(std::memory_order_relaxed) &&
                       shader_infos_stale.exchange(false, std::memory_order_acquire);
    if (!dirty[VideoCommon::Dirty::Shaders] && !stale && stage_engine == maxwell3d) {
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
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    if (IR::GetMode() == IR::Mode::Verify) {
        const Regs& regs = maxwell3d->regs;
        StageSources reg_sources{};
        uint8_t reg_enabled{0};
        for (size_t index = 0; index < NUM_PROGRAMS; ++index) {
            const bool off = !regs.IsShaderConfigEnabled(index) ||
                             (static_cast<Regs::ShaderType>(index) == Regs::ShaderType::Pixel &&
                              !regs.rasterize_enable);
            if (!off) {
                reg_enabled |= static_cast<uint8_t>(1U << index);
                reg_sources[index] = IR::StageProgram(regs, index, Tegra::IsSwitch2Gpu());
            }
        }
        if (sources != reg_sources || enabled_mask != reg_enabled) {
            IR::ReportBackendMismatch(IR::BlockKind::Programs);
        }
    }
    stage_engine = maxwell3d;
    stage_sources = sources;
    for (size_t index = 0; index < NUM_PROGRAMS; ++index) {
        if ((enabled_mask & (1U << index)) == 0) {
            shader_infos[index] = nullptr;
            unique_hashes[index] = 0;
            continue;
        }
        const Regs::ShaderType program{static_cast<Regs::ShaderType>(index)};
        if (block.IsMesh() && program == Regs::ShaderType::Geometry) {
            // A header without code: the mesh program's environment reads its output map.
            shader_infos[index] = nullptr;
            unique_hashes[index] = 0;
            continue;
        }
        const GPUVAddr base_addr{sources[index].code_base};
        const GPUVAddr shader_addr{sources[index].address};
        const uint32_t start_address{static_cast<uint32_t>(shader_addr - base_addr)};
        const std::optional<DAddr> cpu_shader_addr{gpu_memory->GpuToCpuAddress(shader_addr)};
        if (!cpu_shader_addr) {
            LOG_ERROR(HW_GPU, "Invalid GPU address for shader 0x{:016x}", shader_addr);
            shader_infos[index] = nullptr;
            unique_hashes[index] = 0;
            last_shaders_valid = false;
            return false;
        }
        const ShaderInfo* shader_info{TryGet(*cpu_shader_addr)};
        if (!shader_info && Tegra::IsSwitch2Gpu()) {
            shader_info = MakeNativeShaderInfo(shader_addr, *cpu_shader_addr,
                                               StageOf(block, enabled_mask, program), nullptr);
        } else if (!shader_info) {
            GraphicsEnvironment env{*maxwell3d, *gpu_memory, program, *ir_draw, base_addr, start_address};
            shader_info = MakeShaderInfo(env, *cpu_shader_addr);
        }
        if (!shader_info || shader_info->is_rejected) {
            shader_infos[index] = nullptr;
            unique_hashes[index] = 0;
            last_shaders_valid = false;
            return false;
        }
        shader_infos[index] = shader_info;
        unique_hashes[index] = shader_info->unique_hash;
        if (block.IsMesh() && program != Regs::ShaderType::Pixel) {
            unique_hashes[index] ^= MeshStateHash(block);
        }
    }
    last_shaders_valid = true;
    return true;
}

const ShaderInfo* ShaderCache::ComputeShader(const VideoCommon::IR::ComputeCommand& qmd) {
    const GPUVAddr program_base{qmd.program_base};
    const GPUVAddr shader_addr{program_base + qmd.program_start};
    const std::optional<DAddr> cpu_shader_addr{gpu_memory->GpuToCpuAddress(shader_addr)};
    if (!cpu_shader_addr) {
        LOG_ERROR(HW_GPU, "Invalid GPU address for shader 0x{:016x}", shader_addr);
        return nullptr;
    }
    if (const ShaderInfo* const shader = TryGet(*cpu_shader_addr)) {
        if (shader->is_rejected) {
            return nullptr;
        }
        if (shader->native) {
            try {
                CheckTrapGuards(*shader->native, [this, &qmd](uint32_t bank, uint32_t offset) {
                    return ReadComputeConstant(qmd, *gpu_memory, bank, offset);
                });
            } catch (const Shader::Exception&) {
                return nullptr;
            }
        }
        return shader;
    }
    if (Tegra::IsSwitch2Gpu()) {
        const ShaderInfo* const shader =
            MakeNativeShaderInfo(shader_addr, *cpu_shader_addr, Shader::Stage::Compute, &qmd);
        return shader && !shader->is_rejected ? shader : nullptr;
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
        const Tegra::Engines::Maxwell3D::Regs::ShaderType program{static_cast<Tegra::Engines::Maxwell3D::Regs::ShaderType>(index)};
        GraphicsEnvironment& env{result.envs[index]};
        // Looked up by RefreshStages from the draw's programs block
        const GPUVAddr base_addr{stage_sources[index].code_base};
        const uint32_t start_address{static_cast<uint32_t>(stage_sources[index].address - base_addr)};
        if (shader_infos[index]->native) {
            env = GraphicsEnvironment{*maxwell3d, *gpu_memory, program, *ir_draw, base_addr, start_address,
                                      {}, 0, shader_infos[index]->native};
        } else {
            env = GraphicsEnvironment{*maxwell3d, *gpu_memory, program, *ir_draw, base_addr, start_address,
                                      shader_infos[index]->code, shader_infos[index]->size_bytes};
        }
        result.env_ptrs[env_index++] = &env;
    }
}

ShaderInfo* ShaderCache::TryGet(DAddr addr) const {
    std::scoped_lock lock{lookup_mutex};

    const std::unordered_map<uint64_t, std::unique_ptr<Entry>>::const_iterator it = lookup_cache.find(addr);
    if (it == lookup_cache.end()) {
        return nullptr;
    }
    return it->second->data;
}

void ShaderCache::Register(std::unique_ptr<ShaderInfo> data, DAddr addr, size_t size) {
    std::scoped_lock lock{invalidation_mutex, lookup_mutex};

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
    Entry* const entry = NewEntry(addr, addr_end, data.get());

    const uint64_t page_end = (addr_end + YUZU_PAGESIZE - 1) >> YUZU_PAGEBITS;
    for (uint64_t page = addr >> YUZU_PAGEBITS; page < page_end; ++page) {
        invalidation_cache[page].push_back(entry);
    }

    storage.push_back(std::move(data));

    device_memory.UpdatePagesCachedCount(addr, size, 1);
}

void ShaderCache::InvalidatePagesInRegion(DAddr addr, size_t size) {
    const DAddr addr_end = addr + size;
    const uint64_t page_end = (addr_end + YUZU_PAGESIZE - 1) >> YUZU_PAGEBITS;
    for (uint64_t page = addr >> YUZU_PAGEBITS; page < page_end; ++page) {
        std::unordered_map<uint64_t, std::vector<Entry*>>::iterator it = invalidation_cache.find(page);
        if (it == invalidation_cache.end()) {
            continue;
        }
        InvalidatePageEntries(it->second, addr, addr_end);
    }
}

void ShaderCache::RemovePendingShaders() {
    if (marked_for_removal.empty()) {
        return;
    }
    // Remove duplicates
    std::ranges::sort(marked_for_removal);
    marked_for_removal.erase(std::unique(marked_for_removal.begin(), marked_for_removal.end()),
                             marked_for_removal.end());

    boost::container::small_vector<ShaderInfo*, 16> removed_shaders;

    std::scoped_lock lock{lookup_mutex};
    for (Entry* const entry : marked_for_removal) {
        removed_shaders.push_back(entry->data);

        const std::unordered_map<uint64_t, std::unique_ptr<Entry>>::iterator it = lookup_cache.find(entry->addr_start);
        ASSERT(it != lookup_cache.end());
        lookup_cache.erase(it);
    }
    marked_for_removal.clear();

    if (!removed_shaders.empty()) {
        shader_infos_stale.store(true, std::memory_order_release);
        RemoveShadersFromStorage(removed_shaders);
    }
}

void ShaderCache::InvalidatePageEntries(std::vector<Entry*>& entries, DAddr addr, DAddr addr_end) {
    size_t index = 0;
    while (index < entries.size()) {
        Entry* const entry = entries[index];
        if (!entry->Overlaps(addr, addr_end)) {
            ++index;
            continue;
        }

        UnmarkMemory(entry);
        RemoveEntryFromInvalidationCache(entry);
        marked_for_removal.push_back(entry);
    }
}

void ShaderCache::RemoveEntryFromInvalidationCache(const Entry* entry) {
    const uint64_t page_end = (entry->addr_end + YUZU_PAGESIZE - 1) >> YUZU_PAGEBITS;
    for (uint64_t page = entry->addr_start >> YUZU_PAGEBITS; page < page_end; ++page) {
        const std::unordered_map<uint64_t, std::vector<Entry*>>::iterator entries_it = invalidation_cache.find(page);
        ASSERT(entries_it != invalidation_cache.end());
        std::vector<Entry*>& entries = entries_it->second;

        const std::vector<Entry*>::iterator entry_it = std::ranges::find(entries, entry);
        ASSERT(entry_it != entries.end());
        entries.erase(entry_it);
    }
}

void ShaderCache::UnmarkMemory(Entry* entry) {
    if (!entry->is_memory_marked) {
        return;
    }
    entry->is_memory_marked = false;

    const DAddr addr = entry->addr_start;
    const size_t size = entry->addr_end - addr;
    device_memory.UpdatePagesCachedCount(addr, size, -1);
}

void ShaderCache::RemoveShadersFromStorage(std::span<ShaderInfo*> removed_shaders) {
    // A linear search is as fast as a binary search for a few pointers. Above that,
    // the cost of each storage entry grows with the batch, so sort and search instead.
    // The cost per entry does not depend on the storage size, so the limit is fixed.
    constexpr size_t linear_limit = 16;
    if (removed_shaders.size() <= linear_limit) {
        std::erase_if(storage, [&removed_shaders](const std::unique_ptr<ShaderInfo>& shader) {
            return std::ranges::find(removed_shaders, shader.get()) != removed_shaders.end();
        });
    } else {
        const std::less<ShaderInfo *> less = std::less<ShaderInfo*>{};
        std::ranges::sort(removed_shaders, less);
        std::erase_if(storage, [&removed_shaders, less](const std::unique_ptr<ShaderInfo>& shader) {
            return std::ranges::binary_search(removed_shaders, shader.get(), less);
        });
    }
}

ShaderCache::Entry* ShaderCache::NewEntry(DAddr addr, DAddr addr_end, ShaderInfo* data) {
    std::unique_ptr<Entry> entry = std::make_unique<Entry>(Entry{addr, addr_end, data});
    Entry* const entry_pointer = entry.get();

    lookup_cache.emplace(addr, std::move(entry));
    return entry_pointer;
}

const ShaderInfo* ShaderCache::MakeNativeShaderInfo(GPUVAddr gpu_addr, DAddr cpu_addr, Shader::Stage stage,
                                                     const VideoCommon::IR::ComputeCommand* qmd) {
    // Enough of a rejected program to notice that the game replaced it
    constexpr size_t REJECTED_SIZE = 0x100;
    std::unique_ptr<ShaderInfo> info = std::make_unique<ShaderInfo>();
    size_t source_size = REJECTED_SIZE;
    try {
        info->native = LoadNativeProgram(*gpu_memory, gpu_addr, stage, [this, qmd](uint32_t bank, uint32_t offset) -> std::optional<uint32_t> {
            if (qmd == nullptr) {
                return std::nullopt;
            }
            return ReadComputeConstant(*qmd, *gpu_memory, bank, offset);
        });
        info->unique_hash = info->native->hash;
        info->size_bytes = info->native->CodeBytes();
        info->code = info->native->code;
        source_size = info->native->source_size;
        if (stage == Shader::Stage::VertexB) {
            Shader::ProgramHeader header;
            std::memcpy(&header, info->code->data(), sizeof(header));
            info->vertex_input_type_mask = DeclaredInputTypeMask(header);
        }
    } catch (const Shader::Ampere::TrapGuardError& exception) {
        LOG_WARNING(HW_GPU, "Shader at 0x{:x}: {}", gpu_addr, exception.what());
        return nullptr;
    } catch (const Shader::Exception& exception) {
        LOG_ERROR(HW_GPU, "Skipping what uses a stage {} shader: {}", static_cast<uint32_t>(stage), exception.what());
        info->is_rejected = true;
    }
    const ShaderInfo* const result{info.get()};
    Register(std::move(info), cpu_addr, source_size);
    return result;
}

const ShaderInfo* ShaderCache::MakeShaderInfo(GenericEnvironment& env, DAddr cpu_addr) try {
    std::unique_ptr<ShaderInfo> info = std::make_unique<ShaderInfo>();
    if (const std::optional<uint64_t> cached_hash{env.Analyze()}) {
        info->unique_hash = *cached_hash;
        info->size_bytes = env.CachedSizeBytes();
    } else {
        // Slow path, not really hit on commercial games
        // Build a control flow graph to get the real shader size
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_block;
        Shader::Maxwell::Flow::CFG cfg{env, flow_block, env.StartAddress()};
        info->unique_hash = env.CalculateHash();
        info->size_bytes = env.ReadSizeBytes();
    }
    const size_t size_bytes{info->size_bytes};
    const ShaderInfo* const result{info.get()};
    info->code = env.ShareCachedCode(info->size_bytes);
    if (env.ShaderStage() == Shader::Stage::VertexB) {
        info->vertex_input_type_mask = DeclaredInputTypeMask(env.SPH());
    }
    Register(std::move(info), cpu_addr, size_bytes);
    return result;
} catch (const Shader::Exception& exception) {
    LOG_DEBUG(HW_GPU, "Could not analyze shader at 0x{:x}: {}", cpu_addr, exception.what());
    return nullptr;
}

} // namespace VideoCommon
