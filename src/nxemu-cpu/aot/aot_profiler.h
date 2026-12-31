// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T7.2 (C2.1): Hot-function profiler & guest module discovery table.
// Tracks dynamic BL/BLR call targets with low overhead and promotes hot functions
// to the background AOT compilation queue at most once.
#pragma once

#include "aot_cache_format.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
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

// Where indirect calls and jumps go, by the address of the instruction: monomorphic (1 target),
// bimorphic (primary + secondary targets), or kSeveralTargets (megamorphic). It only chooses what
// to compile: the generated code always guards the address at runtime.
inline constexpr uint64_t kSeveralTargets = 1;
struct CallProfileTargets {
    uint64_t primary = kSeveralTargets;
    uint64_t secondary = 0;  // 0 when monomorphic or megamorphic

    constexpr CallProfileTargets() = default;
    constexpr CallProfileTargets(uint64_t p, uint64_t s = 0) : primary(p), secondary(s) {}

    bool IsMonomorphic() const noexcept { return primary != kSeveralTargets && secondary == 0; }
    bool IsBimorphic() const noexcept { return primary != kSeveralTargets && secondary != 0; }
    bool IsMegamorphic() const noexcept { return primary == kSeveralTargets; }
    bool operator==(const CallProfileTargets&) const = default;
};
using CallProfile = std::unordered_map<uint64_t, CallProfileTargets>;

class AotDispatchTable;

struct HotFunctionJob {
    uint64_t guest_pc = 0;
    uint64_t module_base = 0;
    uint64_t module_offset = 0;
    AotModuleKey module_key;
    uint64_t module_size = 0;
    CallTargets targets;
    // Worker-only hints. No host addresses are embedded in compiled code.
    const AotDispatchTable* linked = nullptr;
    // Set to recompile a published function whose accesses keep faulting (Fault::SiteId)
    std::vector<uint32_t> checked_sites;
    // A first compilation asked by a recipe: checked_sites are the checks to build in, not a recheck
    bool from_recipe = false;
    // Set to recompile a published function now that the profile knows where its indirect calls go
    bool from_profile = false;
    // Set to recompile a published caller now that a direct callee has published a summary
    bool from_summary = false;
    // What the published code of a function reads and clobbers. Empty: rely on nothing.
    std::function<AotCalleeSummary(uint64_t)> summary_of;
    // Set on second launch / PGO upgrade for hot functions (enables multi-level inlining & Tier-3 opts)
    bool hot_pgo = false;
    // Set when replacing an already-published entry solely to upgrade it to hot_pgo
    bool from_hot_pgo = false;
    // Set when hot_pgo may specialize FMA NaN chaining for FPCR == 0 (guarded by cmp [r15+fpcr], 0)
    bool fpcr_zero_only = false;
    std::shared_ptr<const CallProfile> profile;
    std::vector<RegisteredModule> modules;  // whose functions can be copied
};

enum class FuncState : uint8_t {
    Cold = 0,
    Queued = 1,
};

struct ProfilerStats {
    uint64_t calls_recorded = 0;
    uint64_t functions_tracked = 0;  // cold or queued
    uint64_t functions_promoted = 0;
    uint64_t functions_compiled = 0;  // each time one is published
    uint64_t functions_failed = 0;
};

// Counts the calls of the functions that are not compiled yet. Compiled and failed ones take no place: the
// limit holds whatever the size of the game or of its cache. When it is reached, a new function replaces a cold one.
// As many failed ones are remembered. Past that, one is forgotten: it is tried again if it is still hot.
class HotFunctionProfiler {
public:
    explicit HotFunctionProfiler(uint32_t hot_threshold = 512, size_t max_tracked = 65536, uint32_t chain_threshold = 2);

    // Registers an executable guest module range [base_addr, base_addr + size).
    void RegisterModule(uint64_t base_addr, uint64_t size, const AotModuleKey& key, CallTargets targets = {});
    void UnregisterModule(uint64_t base_addr);

    // Resolves a guest PC to its owning module and relative offset.
    std::optional<HotFunctionJob> ResolveAddress(uint64_t guest_pc) const;
    std::vector<RegisteredModule> Modules() const;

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
        std::unordered_map<uint64_t, Entry> map;  // cold and queued
        std::unordered_set<uint64_t> failed;
        size_t cursor = 0;
        static constexpr size_t kMaxProbes = 64;
        bool EvictCold();  // false when it met no cold PC
        size_t Forget(uint64_t pc) { return map.erase(pc) + failed.erase(pc); }
        bool Fail(uint64_t pc, size_t capacity);  // false when it was known
    };

    static size_t ShardIndex(uint64_t pc) {
        return static_cast<size_t>((pc >> 2) * 0x9E3779B97F4A7C15ull >> 58) & (kNumShards - 1);
    }

    uint32_t m_hot_threshold;
    uint32_t m_chain_threshold;
    size_t m_shard_capacity;

    mutable std::mutex m_mod_mutex;
    std::vector<RegisteredModule> m_modules;  // sorted by base_addr

    // On the heap, since tests and tools keep their tiers (and this profiler) on the stack
    std::vector<Shard> m_shards = std::vector<Shard>(kNumShards);
    std::atomic<uint64_t> m_calls_recorded{0};
    std::atomic<uint64_t> m_promoted{0};
    std::atomic<uint64_t> m_compiled{0};
    std::atomic<uint64_t> m_failed{0};
};

}  // namespace NxCpu::Aot
