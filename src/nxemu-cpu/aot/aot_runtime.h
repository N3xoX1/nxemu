// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// T7.2 (C2.2): Executable code arena, lock-free AOT dispatch table, and
// low-priority background compilation worker pool wired to T7.1 AotCacheStore.
#pragma once

#include "aot_fault_site.h"
#include "aot_cache_store.h"
#include "aot_profiler.h"
#include "aot_resume_filter.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace NxCpu::Aot {

// Thread-safe executable memory arena for compiled host machine code.
class ExecutableArena {
public:
    explicit ExecutableArena(size_t capacity_bytes = 64ull << 20, size_t slot_bytes = 0);
    ~ExecutableArena();

    ExecutableArena(const ExecutableArena&) = delete;
    ExecutableArena& operator=(const ExecutableArena&) = delete;

    // Copies `size` bytes of machine code into 16-byte aligned executable memory.
    // Returns nullptr if the arena is full or failed to allocate.
    struct SlotFixup { uint32_t offset, slot; };
    const uint8_t* Place(const uint8_t* code, size_t size, std::span<const SlotFixup> fixups = {});
    uint64_t* SlotBase() const { return reinterpret_cast<uint64_t*>(m_reservation); }
    const uint8_t* Base() const noexcept { return m_base; }

    size_t UsedBytes() const;
    size_t CapacityBytes() const { return m_capacity; }
    bool Contains(const void* p) const noexcept {
        if (!m_base || !p) return false;
        const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        const uintptr_t base = reinterpret_cast<uintptr_t>(m_base);
        return addr >= base && addr < base + m_capacity;
    }

private:
    uint8_t* m_reservation = nullptr;
    size_t m_slot_bytes = 0;
    uint8_t* m_base = nullptr;
    size_t m_capacity = 0;
    mutable std::mutex m_mutex;
    size_t m_used = 0;
    size_t m_committed = 0;
};

// Lock-free read-side dispatch table mapping guest_pc -> compiled host entry pointer.
// Native and C++ readers walk the same buckets. Only writers take a lock.
class AotDispatchTable {
public:
    AotDispatchTable() { Reset(); }

    AotDispatchTable(const AotDispatchTable&) = delete;
    AotDispatchTable& operator=(const AotDispatchTable&) = delete;

    // The trampoline and BLR sites read one pointer, then check the full PC.
    // Each target belongs to one table and outlives all its readers. Only
    // the collision link changes after publication, under the writer lock.
    static constexpr uint64_t kNoPc = 0xFFFFFFFFA5B7C3D5ull;  // no guest code there: a kernel address, and odd. An imm32
    struct Target {
        uint64_t pc;
        const uint8_t* host;
        uint32_t guest_insts = 0;
        mutable std::atomic<const Target*> next{nullptr};
        const uint8_t* fast_host = nullptr;  // entry for compiled callers, without the stop check of a finite leaf
        mutable std::atomic<uint64_t> live_pc{kNoPc};  // pc while the table holds this target, for the slots that remember it
        // A resume adapter: an entry inside another function, not a function of its own
        bool resume = false;
    };
    // 2 MiB per tier. A collision never requires a host callback.
    static constexpr size_t kFastCount = 1u << 18;
    const void* FastTable() const noexcept { return m_fast.get(); }

    // Hot path: expected O(1) lookup. Returns nullptr on miss.
    const Target* Find(uint64_t guest_pc) const noexcept;
    const uint8_t* Lookup(uint64_t guest_pc) const noexcept {
        const Target* found = Find(guest_pc);
        return found ? found->host : nullptr;
    }
    // What an indirect call that has not run yet remembers
    static const Target* NoTarget() noexcept;
    // Compiled functions only. The compiler links to these: a resume adapter is no function
    // boundary, and code that jumps to one as if it were would leave the function's frame.
    const uint8_t* LookupFunction(uint64_t guest_pc) const noexcept {
        const Target* found = Find(guest_pc);
        return found && !found->resume ? found->host : nullptr;
    }

    // Owned by PlacedCode and stable across revocation and republication.
    void Publish(const Target& target);
    void Publish(Target&&) = delete;

    // Revokes a single guest_pc or all PCs in [guest_addr, guest_addr + size).
    void Revoke(uint64_t guest_pc);
    size_t RevokeRange(uint64_t guest_addr, uint64_t size);
    void Clear();

    size_t Size() const;

private:
    static constexpr uint64_t kTombstoneKey = ~uint64_t{0};

    using Link = std::atomic<const Target*>;
    Link& Bucket(uint64_t pc) const { return m_fast[(pc >> 2) & (kFastCount - 1)]; }
    // An empty bucket points to one of these. Their PC belongs to another bucket, so code that reads
    // one never takes it for its target.
    static const Target* EmptyBucket(size_t bucket) noexcept;
    void Reset();
    std::unique_ptr<Link[]> m_fast = std::make_unique<Link[]>(kFastCount);
    mutable std::mutex m_write_mutex;
    size_t m_count = 0;
};

// Fixed-base process-wide call slot table shared by all compiled AOT functions.
// Direct-call slots default to a per-target fallback stub (sets st->pc = target_pc, exit = Unsupported)
// and are atomically patched to the compiled host entry when the target is published.
class AotSlotTable {
public:
    static constexpr size_t kMaxSlots = 524288;

    explicit AotSlotTable(uint64_t* slots) : m_slots(slots) {}
    ~AotSlotTable() = default;

    AotSlotTable(const AotSlotTable&) = delete;
    AotSlotTable& operator=(const AotSlotTable&) = delete;

    // Returns the global slot index for a direct/tail call to `target_pc` (or ~0u if table is full).
    // `assumed`: what the caller was compiled to rely on, if anything. Such a slot only ever reaches code
    // that keeps to it, whatever is published later and even while the caller runs: the others get the
    // stub, and the caller leaves the way it does for a function not compiled yet.
    // `published`: the summary of the code `dispatch` has for this target now.
    uint32_t GetOrAllocDirectSlot(uint64_t target_pc, ExecutableArena& arena, const AotDispatchTable& dispatch,
                                  const AotCalleeSummary& assumed = {}, const AotCalleeSummary& published = {});

    // Atomically patches the direct-call slots for `guest_pc` (if allocated) to `host_ptr`.
    void BindTarget(uint64_t guest_pc, const uint8_t* host_ptr, const AotCalleeSummary& published = {});

    void UnbindTarget(uint64_t pc);
    void UnbindAll();

    // The slot of the indirect call or jump at guest address `site`: the AotDispatchTable::Target it reached
    // last, written by the compiled code when the slot is empty or its target left the table. `owner`: the
    // function compiled with it. Once kMaxCells are taken, the others share one that is never sampled.
    uint32_t GetOrAllocTargetCell(uint64_t site, uint64_t owner);
    // Notes what each of these slots holds and empties it. After enough rounds the slot is left alone, and
    // where the call goes is added to `settled`. Then the slot only costs time in the functions of
    // `several`, whose calls change target.
    void SampleTargets(CallProfile& settled, std::vector<uint64_t>& several);
    // Moves out where the calls sampled often enough since the last time go
    CallProfile TakeTargets();
    // Another module may be loaded there: what was seen of its calls no longer counts
    void ForgetTargets(uint64_t guest_addr, uint64_t size);

private:
    struct DirectSlot {
        uint32_t slot = 0;
        AotCalleeSummary assumed;
    };
    struct DirectEntry {
        const uint8_t* fallback_stub = nullptr;
        std::vector<DirectSlot> slots;  // one per different assumption, nearly always one
    };
    void Store(uint32_t slot, const uint8_t* host) noexcept;

    mutable std::mutex m_mutex;
    uint64_t* m_slots;
    size_t m_next_slot = 0;
    std::unordered_map<uint64_t, DirectEntry> m_direct_by_pc;

    struct TargetCell {
        uint64_t site = 0;
        uint64_t target = 0;   // most frequent target
        uint64_t target2 = 0;  // second most frequent target (for bimorphic devirtualization)
        uint32_t slot = 0;
        uint16_t same = 0, same2 = 0, others = 0;
        bool taken = false;
        std::vector<uint64_t> owners;
        uint32_t Rounds() const noexcept { return uint32_t{same} + same2 + others; }
        CallProfileTargets Verdict() const noexcept {
            if (same == 0) return {kSeveralTargets, 0};
            if ((uint32_t{same2} + others) * 8 <= same) return {target, 0};
            if (target2 != 0 && uint32_t{others} * 8 <= (uint32_t{same} + same2)) return {target, target2};
            return {kSeveralTargets, 0};
        }
    };
    static constexpr uint32_t kMinRounds = 8, kMaxRounds = 32;
    static constexpr size_t kMaxCells = kMaxSlots / 4;  // the direct calls need slots too
    uint32_t NewTargetSlot();
    uint32_t m_shared_cell = ~uint32_t{0};
    std::vector<TargetCell> m_cells;
    std::unordered_map<uint64_t, uint32_t> m_cell_by_site;
};

// Pluggable compiler callback invoked on background worker threads.
// Returns true and populates `out_entry` on success; false if unsupported/failed.
using CompileCallback = std::function<bool(const HotFunctionJob& job, AotEntry& out_entry)>;

using CodeBlockReader = std::function<bool(uint64_t, void*, size_t)>;

struct BackgroundTierOptions {
    CodeBlockReader read_code_block; // validate cached ranges against current guest memory
    std::filesystem::path cache_dir;
    AotCacheConfig cache_config;
    size_t max_ram_cache_bytes = 1024ull << 20;
    size_t code_arena_bytes = 1024ull << 20;  // reserved, committed on demand
    uint32_t hot_threshold = 512;
    uint32_t chain_threshold = 2;
    uint32_t max_tracked = 65536;
    uint32_t worker_threads = 2;
    size_t max_pending_jobs = 2048;
    uint32_t late_threshold = 0;
    // Compile the functions of each module's recipe at load, after the hot ones (see aot_recipe.h)
    bool use_recipes = true;
};

struct AotRecipeTarget;

struct BackgroundTierStats {
    AotStoreStats store;
    ProfilerStats profiler;
    size_t arena_used_bytes = 0;
    size_t arena_capacity_bytes = 0;
    size_t dispatch_entries = 0;
    size_t pending_jobs = 0;
    uint64_t compiled_ok = 0;
    uint64_t compiled_fail = 0;
    uint64_t loaded_from_disk = 0;
    uint64_t compile_us = 0;
    uint64_t checked_functions = 0;  // recompiled for accesses that kept faulting
    size_t recipe_pending = 0;        // recipe functions not compiled yet
    uint64_t compiled_from_recipe = 0;
    uint64_t compiled_from_profile = 0;  // recompiled to follow the profile
};

// Orchestrates T7.1 disk cache + C2.1 hot-function profiler + C2.2 background workers
// + lock-free dispatch table. Translation runs off the guest CPU threads.
class AotBackgroundTier {
public:
    AotBackgroundTier(BackgroundTierOptions opts, CompileCallback compile_fn);
    ~AotBackgroundTier();

    AotBackgroundTier(const AotBackgroundTier&) = delete;
    AotBackgroundTier& operator=(const AotBackgroundTier&) = delete;

    // Registers a loaded NSO module and immediately publishes any cached AOT functions from disk.
    // Returns number of functions restored from the persistent disk cache.
    // `more`: other modules follow at once. The recipes wait for them, to copy their functions too.
    size_t RegisterModule(uint64_t base_addr, uint64_t size, const AotModuleKey& key, CallTargets targets = {},
                          bool more = false);

    // Removes an unloaded module (NRO): its functions leave the dispatch table but stay in the
    // cache, ready for the next load of the same code at the same address.
    void UnregisterModule(uint64_t base_addr, uint64_t size);

    // Lock-free hit. Misses take the profiler shard lock and enqueue hot jobs.
    const uint8_t* LookupOrProfile(uint64_t guest_pc, bool from_compiled = false);
    bool PreferReentry(uint64_t pc) const {
        const AotDispatchTable::Target* target = m_dispatch.Find(pc);
        return target && target->guest_insts >= 128;
    }

    // True when pc has native code. A prepared resume site at pc (loop header, after a call) is
    // bound first, so another engine can stop there and hand the core back.
    bool HasEntryOrResume(uint64_t guest_pc);

    // Lock-free lookup only (no profiling).
    const uint8_t* Lookup(uint64_t guest_pc) const noexcept { return m_dispatch.Lookup(guest_pc); }

    // Returns the live callee register/clobber summary for a compiled function (or invalid if absent).
    AotCalleeSummary LookupSummary(uint64_t guest_pc) const;
    // Returns true if the currently live compilation of `guest_pc` was built with PGO hot-function optimizations.
    bool IsHotPgo(uint64_t guest_pc) const;

    const void* FastTable() const noexcept { return m_dispatch.FastTable(); }

    bool PinX8() const noexcept { return (m_opts.cache_config.ir_options & IrOptPinX8) != 0; }
    bool FloatTraps() const noexcept { return (m_opts.cache_config.ir_options & IrOptFloatTraps) != 0; }
    bool RunUntilExit() const noexcept {
        constexpr uint32_t required = IrOptRunUntilExit | IrOptPreemptCheck;
        return (m_opts.cache_config.ir_options & required) == required;
    }

    // Invalidates a guest code range across dispatch table, RAM store, and profiler (SMC / patches).
    size_t InvalidateRange(uint64_t guest_addr, uint64_t size);

    // Clears all published AOT entries and pending jobs (for ClearInstructionCache).
    void ClearAll();

    // Installs the host -> AOT execution trampoline into the executable arena.
    bool InstallTrampoline(const uint8_t* code, size_t size, std::span<const uint8_t> checked_access = {});
    const void* CheckedAccessThunk() const noexcept { return m_checked_access; }
    bool HasTrampoline() const noexcept { return m_trampoline != nullptr; }
    uint64_t Generation() const noexcept { return m_generation.load(std::memory_order_acquire); }

    // Invokes a compiled AOT host entry via the installed trampoline. Returns next guest PC (or 0 on exit).
    uint64_t ExecuteRaw(void* guest_state, uint8_t* membase, const uint8_t* host_entry);

    // The OS fault handler only recovers accesses at an exact recorded instruction offset.
    bool FindTrapSite(uintptr_t faulting_rip, uintptr_t& code_base, Fault::Site& site, uint64_t* owner_pc = nullptr) const;
    // An access that faults on and on sits on pages the GPU keeps writing. Each fault costs an
    // exception round trip, so its function is compiled again with a test before that access.
    void NoteFault(uintptr_t rip, uint64_t owner_pc, const Fault::Site& site);
    // The same for an invalid float operation, found by any address of its code
    void NoteFloatTrap(uintptr_t rip);
    static void CheckedAccess(Fault::PortableContext* ctx) noexcept;
    bool ContainsCodeAddress(const void* p) const noexcept { return m_arena.Contains(p); }

    // Waits until all currently queued background jobs finish (useful for tests/shutdown).
    void WaitIdle();

    // Replaces what the next compilations know of the indirect calls of a module. Its recipe does it at load.
    void LoadProfile(uint64_t base_addr, uint64_t size, const std::vector<AotRecipeTarget>& targets);
    // Looks at where indirect calls went. The workers do it every kSamplePeriod.
    void SampleTargets();
    // Marks a guest function as hot so its module offset is persisted in the v3 recipe and
    // receives PGO multi-level inlining / Tier-3 optimization on subsequent launches.
    void MarkHot(uint64_t guest_pc);
    // Records that guest execution uses FPCR.FZ=1 (and optionally requests FZ-safe recompile of `fallback_pc`).
    void NoteFpcrFz(uint64_t fallback_pc = 0);

    // Atomically saves all modules that gained newly compiled functions since last flush.
    size_t FlushToDisk();

    // The game and version these modules belong to: at shutdown the tier lists them in its
    // title manifest, which an export of the recipes reads (see aot_recipe.h).
    void SetApplication(uint64_t title_id, const std::string& version);

    void Shutdown();
    bool IsShutdown() const noexcept { return m_is_shutdown.load(std::memory_order_acquire); }
    BackgroundTierStats GetStats() const;

private:
    struct DirtyModuleKeyHash {
        size_t operator()(const AotModuleKey& k) const noexcept {
            return static_cast<size_t>(HashBytes64(k.build_id.data(), k.build_id.size(), k.nso_hash));
        }
    };

    void WorkerLoop();
    void RaiseWorkersLocked();
    void LowerWorker();  // for the compilation, unless a thread waits for the workers
    void ClearLocked();
    // Queues the recipe functions of a module that are not published yet
    void QueueRecipe(uint64_t base_addr, uint64_t size, const AotModuleKey& key);
    // Adds the module's resident functions to its recipe file
    bool SaveRecipe(const AotModuleKey& key);
    // Takes the next job, hot ones first. Called with m_queue_mutex held.
    bool PopJobLocked(HotFunctionJob& job);
    size_t InvalidateLocked(uint64_t guest_addr, uint64_t size);
    bool PublishEntry(uint64_t guest_pc, uint64_t module_base, std::shared_ptr<AotEntry>& shared);
    bool LoadEntry(const RegisteredModule& module, AotEntry&& e);

    using HostTrampolineFn = uint64_t (*)(void* guest_state, uint8_t* membase, const void* target_fn);

    BackgroundTierOptions m_opts;
    CompileCallback m_compile_fn;
    ExecutableArena m_arena;
    AotCacheStore m_store;
    HotFunctionProfiler m_profiler;
    AotDispatchTable m_dispatch;
    AotSlotTable m_slot_table;
    HostTrampolineFn m_trampoline = nullptr;
    const void* m_checked_access = nullptr;

    struct PlacedCode {
        uint64_t module_base = 0;
        std::shared_ptr<const AotEntry> entry;  // include slots, relocations and fault sites in the identity
        AotDispatchTable::Target target;
        const PlacedCode* previous_trapped = nullptr;
        bool hot_pgo = false;
    };
    struct ResumeCandidate {
        const PlacedCode* owner;
        const AotResumeSite* site;
        const AotDispatchTable::Target* bound = nullptr;
    };
    void IndexResumes(const PlacedCode& owner);
    bool BindResume(uint64_t guest_pc);
    void DropResumes(const PlacedCode& owner);
    void IndexLivePages(uint64_t guest_pc, const PlacedCode& placed);
    void UnindexLivePages(uint64_t guest_pc, const PlacedCode& placed);
    void RecordSummaryLocked(uint64_t guest_pc, const AotEntry& entry);
    // False when a function `entry` calls was republished since and no longer keeps to what it relies on
    bool SummariesHoldLocked(const AotEntry& entry) const;
    void QueueForSummaryLocked(uint64_t guest_pc);
    // Then the caller is compiled without relying on anything: functions calling each other could go on
    static constexpr uint8_t kMaxSummaryRecompiles = 4;
    ResumeFilter m_resume_filter;
    std::unordered_map<uint64_t, ResumeCandidate> m_resumes;
    mutable std::mutex m_summary_mutex;
    std::unordered_map<uint64_t, AotCalleeSummary> m_summaries;
    std::unordered_map<uint64_t, std::vector<uint64_t>> m_summary_dependents;
    std::unordered_map<uint64_t, std::vector<uint64_t>> m_summary_waiters;
    std::unordered_map<uint64_t, uint8_t> m_summary_recompiles;
    struct DeferredEntry {
        RegisteredModule module;
        AotEntry entry;
    };
    std::vector<RegisteredModule> m_recipe_modules;  // whose recipes are not queued yet
    std::vector<DeferredEntry> m_deferred;  // from the disk cache, waiting for the code of another module
    std::deque<AotDispatchTable::Target> m_adapters;
    // Serialize publication with revocation, never hold this lock while compiling.
    mutable std::mutex m_placed_mutex;
    struct Change {
        uint64_t address = 0;
        uint64_t size = 0; // zero denotes a full clear
        bool Overlaps(uint64_t start, uint64_t bytes) const;
        bool Affects(uint64_t pc, uint64_t base, const AotEntry& entry) const;
    };
    // Only writers and finishing workers inspect the history under m_placed_mutex.
    // Fall back to dropping the translation if the ring wrapped while compiling.
    std::array<Change, 16> m_changes{};
    std::atomic<uint64_t> m_generation{0};
    std::unordered_map<uint64_t, const PlacedCode*> m_live;
    std::unordered_map<uint64_t, std::vector<uint64_t>> m_page_live;
    std::unordered_map<uint64_t, std::deque<PlacedCode>> m_placed;

    // Place() is monotonic. A signal handler can walk back from the newest
    // overlapping blob without taking a lock or observing a mutating container.
    static constexpr size_t kTrapBucketBytes = 16384;
    using TrapHead = std::atomic<const PlacedCode*>;
    static_assert(TrapHead::is_always_lock_free);
    std::unique_ptr<TrapHead[]> m_trap_heads;
    const PlacedCode* m_last_trapped = nullptr;

    // Fault counts by host address, filled from the fault handler: fixed size, no lock
    const PlacedCode* FindTrappedCode(uintptr_t rip, uintptr_t& code_base) const;
    struct FaultCount {
        std::atomic<uintptr_t> rip{0};
        std::atomic<uint32_t> count{0};
    };
    static constexpr size_t kFaultCounts = 4096;
    static constexpr uint32_t kFaultsBeforeCheck = 64;
    std::unique_ptr<FaultCount[]> m_fault_counts = std::make_unique<FaultCount[]>(kFaultCounts);
    void RequestCheck(uint64_t owner_pc, uint32_t id);
    bool MergeChecks(HotFunctionJob& job);
    void* m_veh_handle = nullptr;
#if (defined(__linux__) || defined(__APPLE__)) && defined(__x86_64__)
    bool m_posix_fault_installed = false;
#endif
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    struct HostSampler;
    std::unique_ptr<HostSampler> m_sampler;
#endif

    mutable std::mutex m_queue_mutex;
    std::condition_variable m_queue_cv;
    std::condition_variable m_idle_cv;
    std::deque<HotFunctionJob> m_queue;
    struct RecipeWork {
        uint64_t guest_pc = 0;
        AotModuleKey key;
        std::vector<uint32_t> checked_sites;
        bool from_profile = false;
        bool from_summary = false;
        bool hot_pgo = false;
        bool from_hot_pgo = false;
        bool no_summaries = false;
    };
    std::deque<RecipeWork> m_recipe_queue;  // compiled only while m_queue is empty
    void RecordHotOffset(const AotModuleKey& key, uint64_t offset);
    bool IsHotOffset(const AotModuleKey& key, uint64_t offset) const;
    void RequestFzFallback(uint64_t guest_pc);
    mutable std::mutex m_hot_mutex;
    std::unordered_map<AotModuleKey, std::vector<uint64_t>, DirtyModuleKeyHash> m_hot_offsets;
    std::atomic<bool> m_seen_fpcr_fz{false};
    static constexpr size_t kMaxHotOffsetsPerModule = 4096;

    // Where the indirect calls of the loaded modules go, read from their recipes. Replaced as a whole, under
    // m_queue_mutex: a compilation keeps the one it started with. m_profile_mutex, taken first: its writers.
    std::mutex m_profile_mutex;
    std::shared_ptr<const CallProfile> m_profile = std::make_shared<CallProfile>();
    // Queues the published functions of a module that still have a slot for a call the profile knows
    void QueueProfiled(uint64_t base_addr, uint64_t size, const AotModuleKey& key);
    // What this session learned and no recipe has yet, by module
    void CollectTargets();
    std::mutex m_learned_mutex;
    std::unordered_map<AotModuleKey, std::vector<AotRecipeTarget>, DirtyModuleKeyHash> m_learned;
    static constexpr std::chrono::milliseconds kSamplePeriod{1000};
    std::atomic<int64_t> m_last_sample{0};

    std::mutex m_app_mutex;
    uint64_t m_title_id = 0;
    std::string m_title_version;
    std::vector<AotModuleKey> m_session_modules;
    void SaveTitleManifest();
    size_t m_active_workers = 0;
    size_t m_waiting = 0;  // threads in WaitIdle
    std::mutex m_shutdown_mutex;
    bool m_stop = false;
    std::atomic<bool> m_is_shutdown{false};

    mutable std::mutex m_dirty_mutex;
    std::unordered_map<AotModuleKey, bool, DirtyModuleKeyHash> m_dirty_modules;

    std::vector<std::thread> m_workers;
    std::atomic<uint64_t> m_compiled_ok{0};
    std::atomic<uint64_t> m_compiled_fail{0};
    std::atomic<uint64_t> m_loaded_from_disk{0};
    std::atomic<uint64_t> m_compile_us{0};
    std::atomic<uint64_t> m_checked_functions{0};
    std::atomic<uint64_t> m_compiled_from_recipe{0};
    std::atomic<uint64_t> m_compiled_from_profile{0};
};

}  // namespace NxCpu::Aot
