// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T7.2 (C2.1): Hot-function profiler & guest module discovery table.
// Tracks dynamic BL/BLR call targets with low overhead and promotes hot functions
// to the background AOT compilation queue at most once.
#pragma once

#include "aot_cache_format.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace NxCpu::Aot {

// One bit per A64 instruction. A direct BL target is a candidate tail-call
// boundary, never a reason to drop live registers or elide an instruction.
using CallTargets = std::shared_ptr<const std::vector<uint64_t>>;
CallTargets IndexCallTargets(const uint8_t* text, size_t bytes);

struct RegisteredModule {
    uint64_t base_addr = 0;
    uint64_t size = 0;
    AotModuleKey key;
    CallTargets targets;
};

class AotDispatchTable;

struct HotFunctionJob {
    uint64_t guest_pc = 0;
    uint64_t module_base = 0;
    uint64_t module_offset = 0;
    AotModuleKey module_key;
    uint64_t module_size = 0;
    CallTargets targets;
    bool allow_abi = true;
    // Worker-only hints. No host addresses are embedded in compiled code.
    const AotDispatchTable* linked = nullptr;
    // Set to recompile a published function whose accesses keep faulting (Fault::SiteId)
    std::vector<uint32_t> checked_sites;
    // A first compilation asked by a recipe: checked_sites are the checks to build in, not a recheck
    bool from_recipe = false;
};

enum class FuncState : uint8_t {
    Cold = 0,
    Queued = 1,
    Compiled = 2,
    Failed = 3,
};

struct ProfilerStats {
    uint64_t calls_recorded = 0;
    uint64_t functions_tracked = 0;
    uint64_t functions_promoted = 0;
    uint64_t functions_compiled = 0;
    uint64_t functions_failed = 0;
};

class HotFunctionProfiler {
public:
    explicit HotFunctionProfiler(uint32_t hot_threshold = 512, size_t max_tracked = 65536, uint32_t chain_threshold = 2,
                                 uint32_t late_threshold = 0);

    // Registers an executable guest module range [base_addr, base_addr + size).
    void RegisterModule(uint64_t base_addr, uint64_t size, const AotModuleKey& key, CallTargets targets = {});
    void UnregisterModule(uint64_t base_addr);

    // Resolves a guest PC to its owning module and relative offset.
    bool OverlapsModule(uint64_t address, uint64_t size) const;
    std::optional<HotFunctionJob> ResolveAddress(uint64_t guest_pc) const;

    // Records a call to `guest_pc`. Returns a HotFunctionJob on the exact call
    // that crosses `hot_threshold` (guaranteed at-most-once promotion per PC).
    std::optional<HotFunctionJob> RecordCall(uint64_t guest_pc, bool from_compiled = false);

    // State transitions driven by background compiler / disk cache loader.
    void MarkCompiled(uint64_t guest_pc);
    void MarkFailed(uint64_t guest_pc);
    void Retry(uint64_t guest_pc);
    void Forget(uint64_t guest_pc);

    // Resets state for any tracked functions inside [guest_addr, guest_addr + size).
    size_t InvalidateRange(uint64_t guest_addr, uint64_t size);

    // Clears all per-PC tracking state while keeping registered modules intact (for ClearInstructionCache).
    void ResetTracking();

    void Clear();
    ProfilerStats GetStats() const;

private:
    struct Entry {
        uint32_t hits = 0;
        FuncState state = FuncState::Cold;
    };

    static constexpr size_t kNumShards = 64;
    struct Shard {
        mutable std::mutex mutex;
        std::unordered_map<uint64_t, Entry> map;
        struct Candidate { uint64_t pc = 0; uint32_t hits = 0; };
        std::array<Candidate, 32> candidates{};
        size_t cursor = 0;
        bool AdmitLate(uint64_t pc, uint32_t threshold);
    };

    static size_t ShardIndex(uint64_t pc) {
        return static_cast<size_t>((pc >> 2) * 0x9E3779B97F4A7C15ull >> 58) & (kNumShards - 1);
    }

    uint32_t m_hot_threshold;
    uint32_t m_chain_threshold;
    size_t m_max_tracked;
    uint32_t m_late_threshold;

    mutable std::mutex m_mod_mutex;
    std::vector<RegisteredModule> m_modules;  // sorted by base_addr

    // 42 KiB: on the heap, since tests and tools keep their tiers (and this profiler) on the stack
    std::vector<Shard> m_shards = std::vector<Shard>(kNumShards);
    std::atomic<uint64_t> m_calls_recorded{0};
    std::atomic<uint64_t> m_promoted{0};
    std::atomic<uint64_t> m_compiled{0};
    std::atomic<uint64_t> m_failed{0};
};

}  // namespace NxCpu::Aot
