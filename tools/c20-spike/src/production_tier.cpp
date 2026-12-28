// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "production_tier.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace C20 {

using namespace NxCpu::Aot;

ProductionTier::ProductionTier(GuestMemory& mem, const Options& options) : m_mem(mem) {
    AotCompilerOptions compiler_options = AotCompilerOptions::Production(options.recomp);
    compiler_options.hw_write_track = options.no_write_marks;  // false with Vulkan: the page table has a write tracking map
    compiler_options.fast_nan = options.no_nan_checks;
    BackgroundTierOptions tier;
    tier.hot_threshold = tier.chain_threshold = 1;
    tier.worker_threads = 1;
    tier.code_arena_bytes = options.arena_bytes;
    tier.cache_dir = options.cache_dir;
    tier.cache_config = compiler_options.ToCacheConfig();
    const auto readable = [&mem](u64 pc, size_t size) {
        return std::any_of(mem.regions.begin(), mem.regions.end(), [&](const Region& r) { return pc >= r.base && size <= r.size && pc - r.base <= r.size - size; });
    };
    tier.read_code_block = [&mem, readable](u64 pc, void* dst, size_t size) {
        if (!readable(pc, size)) return false;
        std::memcpy(dst, mem.base + pc, size);
        return true;
    };
    const auto read = [&mem, readable](u64 pc) { return readable(pc, 4) ? std::optional<u32>(mem.Read32(pc)) : std::nullopt; };
    CompileCallback compile = AotCompiler(compiler_options).MakeCompileCallback(read, {}, 0, tier.read_code_block);
    if (options.hot) {
        compile = [this, normal = std::move(compile)](const HotFunctionJob& job, AotEntry& entry) {
            HotFunctionJob hot = job;
            hot.hot_pgo = true;
            if (!job.from_hot_pgo) hot.fpcr_zero_only = m_fpcr_zero_only;  // else: asked again without it
            return normal(hot, entry);
        };
    }
    const auto record = [this, compile](const HotFunctionJob& job, AotEntry& entry) {
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        const bool ok = compile(job, entry);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (ok) {
            const Code rec{job.guest_pc, entry.code, entry.entry_offset, entry.guest_inst_count, ms};
            std::vector<Code>::iterator it = std::find_if(m_code.begin(), m_code.end(), [&](const Code& c) { return c.pc == job.guest_pc; });
            if (it != m_code.end()) *it = rec;
            else m_code.push_back(rec);
        }
        return ok;
    };
    m_tier = std::make_unique<AotBackgroundTier>(std::move(tier), options.keep_code ? CompileCallback(record) : compile);
    m_ready = AotCompiler::InstallTrampoline(*m_tier);
}

void ProductionTier::AddModule(u64 base, u64 size, const AotModuleKey& key, bool more) {
    m_tier->RegisterModule(base, size, key, IndexCallTargets(m_mem.base + base, size), more);
}

void ProductionTier::AddModule(u64 base, u64 size, bool more) {
    AddModule(base, size, MakeModuleKey(m_mem.base + base, size, base), more);
}

const u8* ProductionTier::Entry(u64 pc) {
    if (const u8* entry = m_tier->LookupOrProfile(pc, true)) return entry;
    m_tier->WaitIdle();
    return m_tier->LookupOrProfile(pc, true);
}

u64 ProductionTier::Execute(GuestState& st, const u8* entry, u32 max_chain) {
    return AotCompiler::Execute(*m_tier, st, m_mem.base, entry, max_chain);
}

}  // namespace C20
