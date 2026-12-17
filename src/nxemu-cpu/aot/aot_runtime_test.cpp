// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// End-to-end test for T7.2: HotFunctionProfiler + ExecutableArena +
// lock-free AotDispatchTable + AotBackgroundTier + T7.1 disk persistence.
// Release builds define NDEBUG: the checks below must still run.
#undef NDEBUG
#include "aot_runtime.h"
#include "aot_recipe.h"

#include <atomic>
#include <chrono>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <thread>
#include <vector>

using namespace NxCpu::Aot;

namespace {

AotModuleKey MakeKey(uint8_t tag) {
    AotModuleKey k;
    for (size_t i = 0; i < k.build_id.size(); ++i) {
        k.build_id[i] = static_cast<uint8_t>(tag + i * 13);
    }
    k.nso_hash = 0xCAFEBABE00000000ull | tag;
    return k;
}

// Tiny host-ABI function returning x + imm8.
//   89 C8 / F8   mov eax, ecx (Win64) or edi (SysV)
//   83 C0 <imm>  add eax, imm8
//   C3           ret
std::vector<uint8_t> EmitAddImmX64(uint8_t imm) {
#ifdef _WIN32
    constexpr uint8_t src = 0xC8;
#else
    constexpr uint8_t src = 0xF8;
#endif
    return {0x89, src, 0x83, 0xC0, imm, 0xC3};
}

void TestPromotionExecuteAndSecondBoot() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_t72_runtime_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    const AotCacheConfig cfg = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, AbiId::OwnRecompAapcs,
                                                     IrOptFmaFusion | IrOptFastNan | IrOptHwWriteTrack | IrOptAapcsAbi);
    const AotModuleKey key = MakeKey(0x33);
    constexpr uint64_t kModBase1 = 0x80006000ull;
    constexpr uint64_t kModBase2 = 0x90006000ull;  // ASLR base shift on 2nd boot!
    constexpr uint64_t kModSize = 0x100000ull;

    std::atomic<uint32_t> compile_calls{0};
    auto compiler = [&](const HotFunctionJob& job, AotEntry& out) -> bool {
        compile_calls.fetch_add(1, std::memory_order_relaxed);
        const uint8_t add_val = static_cast<uint8_t>((job.module_offset >> 8) & 0x7F);
        out.module_offset = job.module_offset;
        out.entry_offset = 0;
        out.guest_inst_count = 4;
        out.code = EmitAddImmX64(add_val);
        out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 0, job.module_offset});
        return true;
    };

    // --- Boot 1: cold -> hot promotion -> background compile -> execute -> persist ---
    {
        BackgroundTierOptions opts;
        opts.cache_dir = dir;
        opts.cache_config = cfg;
        opts.hot_threshold = 16;
        opts.worker_threads = 2;

        AotBackgroundTier tier(opts, compiler);
        assert(tier.RegisterModule(kModBase1, kModSize, key) == 0);

        const uint64_t fn_hot = kModBase1 + 0x0500;   // add_val = 5
        const uint64_t fn_cold = kModBase1 + 0x0900;  // stays cold

        // Cold function: 10 calls < threshold 16 -> never compiled
        for (int i = 0; i < 10; ++i) {
            assert(tier.LookupOrProfile(fn_cold) == nullptr);
        }
        // Hot function: 16 calls -> promoted on 16th call
        for (int i = 0; i < 16; ++i) {
            (void)tier.LookupOrProfile(fn_hot);
        }
        tier.WaitIdle();

        const uint8_t* code = tier.Lookup(fn_hot);
        assert(code != nullptr);
        assert(tier.Lookup(fn_cold) == nullptr);
        assert(compile_calls.load() == 1);

#if defined(_M_X64) || defined(__x86_64__)
        using Fn = int (*)(int);
        const Fn fn = reinterpret_cast<Fn>(const_cast<uint8_t*>(code));
        assert(fn(100) == 105);
        assert(fn(-5) == 0);
#endif
        assert(tier.FlushToDisk() == 1);
    }

    // --- Boot 2 (different ASLR base kModBase2!): instant load from disk, 0 background compiles ---
    {
        compile_calls.store(0);
        BackgroundTierOptions opts;
        opts.cache_dir = dir;
        opts.cache_config = cfg;
        opts.hot_threshold = 16;
        opts.worker_threads = 2;

        AotBackgroundTier tier(opts, compiler);
        const size_t restored = tier.RegisterModule(kModBase2, kModSize, key);
        assert(restored == 1);
        assert(compile_calls.load() == 0);

        const uint64_t fn_hot_aslr = kModBase2 + 0x0500;
        const uint8_t* code = tier.Lookup(fn_hot_aslr);
        assert(code != nullptr);
#if defined(_M_X64) || defined(__x86_64__)
        using Fn = int (*)(int);
        const Fn fn = reinterpret_cast<Fn>(const_cast<uint8_t*>(code));
        assert(fn(37) == 42);
#endif
        // Invalidate guest range -> revoked immediately from dispatch table
        assert(tier.InvalidateRange(fn_hot_aslr, 16) == 1);
        assert(tier.Lookup(fn_hot_aslr) == nullptr);
    }

    std::filesystem::remove_all(dir, ec);
    std::printf("[PASS] TestPromotionExecuteAndSecondBoot\n");
}

void TestTrapLookupAfterInvalidation() {
    BackgroundTierOptions opts;
    opts.cache_config.ir_options |= IrOptVerifiedAbi; // memory only
    opts.hot_threshold = opts.worker_threads = 1;
    AotBackgroundTier tier(opts, [](const HotFunctionJob& job, AotEntry& entry) {
        entry.entry_offset = 16;
        entry.code.resize(job.module_offset == 0 ? 32784 : 64);
        entry.trap_sites.push_back({4, 8, Fault::LoadGpr, 4});
        if (!job.module_offset) entry.trap_sites.push_back({32768, 32772, Fault::StoreGpr, 4});
        return true;
    });
    constexpr uint64_t base = 0x80000000;
    tier.RegisterModule(base, 0x1000, MakeKey(0x49));
    tier.LookupOrProfile(base);
    tier.LookupOrProfile(base + 4);
    tier.WaitIdle();
    assert(tier.Lookup(base) && tier.Lookup(base + 4));
    const uintptr_t first = reinterpret_cast<uintptr_t>(tier.Lookup(base)) - 16;
    const uintptr_t second = reinterpret_cast<uintptr_t>(tier.Lookup(base + 4)) - 16;
    uintptr_t owner{};
    Fault::Site site{};
    assert(tier.FindTrapSite(first + 4, owner, site) && owner == first);
    assert(tier.FindTrapSite(second + 4, owner, site) && owner == second);
    assert(!tier.FindTrapSite(second + 5, owner, site));
    assert(!tier.FindTrapSite(first - 1, owner, site));
    tier.ClearAll();
    // Revocation cannot discard trap metadata for code another core still runs.
    assert(tier.FindTrapSite(first + 32768, owner, site));
    assert(owner == first && site.kind == Fault::StoreGpr && site.resume_offset == 32772);
}

void TestCallerPatch() {
    BackgroundTierOptions opts;
    opts.cache_config.ir_options |= IrOptVerifiedAbi;
    opts.hot_threshold = opts.worker_threads = 1;
    std::atomic<bool> allowed{false};
    AotBackgroundTier tier(opts, [&](const HotFunctionJob& job, AotEntry& entry) {
        allowed.store(job.allow_abi);
        entry.code = EmitAddImmX64(3);
        return true;
    });
    constexpr uint64_t pc = 0x81000000;
    tier.RegisterModule(pc, 0x2000, MakeKey(0x79));
    tier.LookupOrProfile(pc);
    tier.WaitIdle();
    assert(allowed && tier.Lookup(pc));
    assert(!tier.InvalidateRange(pc + 0x2000, 4) && tier.Lookup(pc));
    assert(tier.InvalidateRange(pc + 0x1000, 4) == 1 && !tier.Lookup(pc));
    tier.LookupOrProfile(pc);
    tier.WaitIdle();
    assert(!allowed && tier.Lookup(pc));
    assert(tier.FlushToDisk() == 0);
}

void TestInvalidationDuringCompile() {
    BackgroundTierOptions opts;
    opts.cache_dir = std::filesystem::temp_directory_path() / "nxemu_aot_invalidation_test";
    std::filesystem::remove_all(opts.cache_dir);
    opts.hot_threshold = opts.worker_threads = opts.max_pending_jobs = 1;
    std::atomic<bool> started{false}, release{false};
    AotBackgroundTier tier(opts, [&](const HotFunctionJob& job, AotEntry& entry) {
        started.store(true);
        while (!release.load()) std::this_thread::yield();
        entry.code = EmitAddImmX64(3);
        entry.guest_ranges.push_back({job.module_offset, 4});
        entry.guest_ranges.push_back({job.module_offset + 0x800, 4});
        return true;
    });
    constexpr uint64_t pc = 0x81000000;
    tier.RegisterModule(pc, 0x2000, MakeKey(0x79));
    tier.LookupOrProfile(pc);
    while (!started.load()) std::this_thread::yield();
    tier.ClearAll();
    release.store(true);
    tier.WaitIdle();
    assert(!tier.Lookup(pc) && !tier.GetStats().compiled_ok);
    tier.LookupOrProfile(pc);
    tier.WaitIdle();
    assert(tier.Lookup(pc));
    assert(tier.InvalidateRange(pc + 0x800, 1) == 1 && !tier.Lookup(pc));
    tier.Shutdown();
    std::filesystem::remove_all(opts.cache_dir);
}

void TestConcurrentDispatchAndPromotion() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_t72_conc_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    const AotCacheConfig cfg = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, AbiId::OwnRecompAapcs, IrOptFmaFusion);
    const AotModuleKey key = MakeKey(0x55);
    constexpr uint64_t kModBase = 0x80006000ull;

    BackgroundTierOptions opts;
    opts.cache_dir = dir;
    opts.cache_config = cfg;
    opts.hot_threshold = 8;
    opts.worker_threads = 4;

    AotBackgroundTier tier(opts, [](const HotFunctionJob& job, AotEntry& out) -> bool {
        out.module_offset = job.module_offset;
        out.entry_offset = 0;
        out.code = EmitAddImmX64(1);
        out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 0, job.module_offset});
        return true;
    });
    tier.RegisterModule(kModBase, 0x200000ull, key);

    // Ensure the readers have one published entry even on a busy test host.
    for (unsigned i = 0; i < opts.hot_threshold; ++i) tier.LookupOrProfile(kModBase);
    tier.WaitIdle();
    assert(tier.Lookup(kModBase));

    // 4 simulated guest CPU cores hammering LookupOrProfile + occasional InvalidateRange
    std::vector<std::thread> cores;
    std::atomic<uint64_t> dispatch_hits{0};
    for (int c = 0; c < 4; ++c) {
        cores.emplace_back([&, c] {
            for (int iter = 0; iter < 500; ++iter) {
                const uint64_t pc = kModBase + 0x1000ull * static_cast<uint64_t>((c * 17 + iter) % 64);
                if (const uint8_t* ptr = tier.LookupOrProfile(pc)) {
                    dispatch_hits.fetch_add(1, std::memory_order_relaxed);
                    (void)ptr;
                }
                if (iter == 250 && c == 0) {
                    tier.InvalidateRange(kModBase + 0x2000ull, 0x1000ull);
                }
            }
        });
    }
    for (std::thread& th : cores) th.join();
    tier.WaitIdle();

    const BackgroundTierStats st = tier.GetStats();
    assert(st.compiled_ok >= 63);
    assert(st.dispatch_entries >= 63);
    assert(dispatch_hits.load() > 0);
    tier.Shutdown();

    std::filesystem::remove_all(dir, ec);
    std::printf("[PASS] TestConcurrentDispatchAndPromotion (compiled=%llu, hits=%llu)\n",
                static_cast<unsigned long long>(st.compiled_ok),
                static_cast<unsigned long long>(dispatch_hits.load()));
}

}  // namespace

void TestPlacedCodeReleasedFromHeap() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_runtime_ram_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    AotModuleKey mod{};
    mod.build_id[0] = 0x5A;
    mod.nso_hash = 0x123456789ABCDEF0ull;
    const uint64_t base = 0x80000000ull;

    BackgroundTierOptions opts;
    opts.cache_dir = dir;
    opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 29, AbiId::OwnStrict, IrOptNone);
    opts.hot_threshold = 2;
    opts.worker_threads = 1;

    constexpr size_t kCodeSize = 64 * 1024;
    auto compile = [](const HotFunctionJob& job, AotEntry& out) -> bool {
        out.module_offset = job.module_offset;
        out.entry_offset = 0;
        out.guest_inst_count = 4;
        out.code.assign(kCodeSize, 0x90);
        // Simulate a RIP-relative call slot relocation at offset 8 with non-zero placeholder.
        const uint32_t placeholder = 0x12345678u;
        std::memcpy(out.code.data() + 8, &placeholder, sizeof(placeholder));
        out.code[kCodeSize - 1] = 0xC3;
        out.slots.push_back(AotSlot{0, SlotKind::DirectCall, 1, 0x2000});
        out.relocations.push_back(AotRelocation{8, RelocKind::RipSlot, 0, 0, 0});
        return true;
    };

    {
        AotBackgroundTier tier(opts, compile);
        tier.RegisterModule(base, 0x100000, mod);
        for (int i = 0; i < 4; ++i) {
            (void)tier.LookupOrProfile(base + 0x1000);
        }
        tier.WaitIdle();
        assert(tier.Lookup(base + 0x1000) != nullptr);
        const BackgroundTierStats stats = tier.GetStats();
        assert(stats.arena_used_bytes >= kCodeSize);
        // Heap store must NOT retain the duplicate 64 KiB code buffer after arena placement.
        assert(stats.store.resident_bytes < 4096);
        assert(tier.FlushToDisk() == 1);
    }

    // Reload from disk into a fresh tier and verify the reconstructed code loads and drops heap copy again.
    {
        AotBackgroundTier tier(opts, nullptr);
        const size_t loaded = tier.RegisterModule(base, 0x100000, mod);
        assert(loaded == 1);
        const uint8_t* host = tier.Lookup(base + 0x1000);
        assert(host != nullptr);
        assert(host[0] == 0x90 && host[kCodeSize - 1] == 0xC3);
        const BackgroundTierStats stats = tier.GetStats();
        assert(stats.store.resident_bytes < 4096);
    }

    std::filesystem::remove_all(dir, ec);
}

// A recipe rebuilds the functions of a deleted cache without waiting for them to become hot
void TestRecipeRebuild() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_t72_recipe_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const AotCacheConfig cfg = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 7, AbiId::OwnStrict, 0);
    const AotModuleKey key = MakeKey(0x44);
    constexpr uint64_t kBase = 0x80006000ull;
    constexpr uint64_t kSize = 0x100000ull;
    std::atomic<uint32_t> compile_calls{0};
    std::atomic<uint32_t> recipe_checks{0};
    auto compiler = [&](const HotFunctionJob& job, AotEntry& out) -> bool {
        compile_calls.fetch_add(1, std::memory_order_relaxed);
        if (job.from_recipe && job.checked_sites == std::vector<uint32_t>{0x123}) recipe_checks.fetch_add(1);
        out.module_offset = job.module_offset;
        out.guest_inst_count = 4;
        out.code = EmitAddImmX64(1);
        out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 0, job.module_offset});
        if (job.module_offset == 0x700) {
            AotTrapSite site;
            site.resume_offset = 2;
            site.bytes = 4;
            site.id = 0x123u | Fault::kSiteChecked;
            out.trap_sites.push_back(site);
        }
        return true;
    };
    BackgroundTierOptions opts;
    opts.cache_dir = dir;
    opts.cache_config = cfg;
    opts.hot_threshold = 16;
    {
        AotBackgroundTier tier(opts, compiler);
        tier.RegisterModule(kBase, kSize, key);
        for (const uint64_t off : {0x500ull, 0x600ull, 0x700ull}) {
            for (int i = 0; i < 16; ++i) (void)tier.LookupOrProfile(kBase + off);
        }
        tier.WaitIdle();
        assert(compile_calls.load() == 3);
        assert(tier.FlushToDisk() == 1);
    }
    const std::filesystem::path recipe_path = dir / RecipeFileName(key);
    AotRecipe recipe;
    assert(ReadRecipeFile(recipe_path, recipe) && recipe.entries.size() == 3);
    assert((recipe.entries[2] == AotRecipeEntry{0x700, {0x123}}));
    // A new build: no compiled code left, only the recipe
    for (const std::filesystem::directory_entry& f : std::filesystem::directory_iterator(dir)) {
        if (f.path().extension() == ".nxaot") std::filesystem::remove(f.path());
    }
    compile_calls.store(0);
    {
        AotBackgroundTier tier(opts, compiler);
        assert(tier.RegisterModule(kBase + 0x10000000ull, kSize, key) == 0);
        tier.WaitIdle();
        assert(compile_calls.load() == 3 && recipe_checks.load() == 1);
        assert(tier.GetStats().compiled_from_recipe == 3);
        for (const uint64_t off : {0x500ull, 0x600ull, 0x700ull}) assert(tier.Lookup(kBase + 0x10000000ull + off));
        assert(tier.FlushToDisk() == 1);
    }
    // Warm: the cache serves everything, the recipe asks for nothing. A cache made
    // before recipes gets its recipe and title manifest at shutdown.
    std::filesystem::remove(recipe_path);
    compile_calls.store(0);
    {
        AotBackgroundTier tier(opts, compiler);
        tier.SetApplication(0x0100F2C0115B6000ull, "1.2.1");
        assert(tier.RegisterModule(kBase, kSize, key) == 3);
        tier.WaitIdle();
        assert(compile_calls.load() == 0);
    }
    assert(ReadRecipeFile(recipe_path, recipe) && recipe.entries.size() == 3);
    AotTitleManifest manifest;
    assert(ReadTitleManifest(TitleManifestPath(dir, 0x0100F2C0115B6000ull, "1.2.1"), manifest));
    assert(manifest.modules == std::vector<AotModuleKey>{key});
    assert(ExportRecipePack(dir, 0x0100F2C0115B6000ull, "1.2.1", dir / "game.nxaotpack") == 3);
    // Recipes off: nothing compiled at load
    for (const std::filesystem::directory_entry& f : std::filesystem::directory_iterator(dir)) {
        if (f.path().extension() == ".nxaot") std::filesystem::remove(f.path());
    }
    opts.use_recipes = false;
    {
        AotBackgroundTier tier(opts, compiler);
        tier.RegisterModule(kBase, kSize, key);
        tier.WaitIdle();
        assert(compile_calls.load() == 0);
    }
    std::filesystem::remove_all(dir, ec);
    std::printf("[PASS] TestRecipeRebuild\n");
}

// A recipe job and a hot job compile the same function at once into different code (the recipe
// brings its checked accesses): the second publish replaces the first, whose resume adapter must
// go with it, or invalidating the function leaves the adapter reachable.
void TestReplacedCopyDropsResumes() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_t72_resume_replace_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    BackgroundTierOptions opts;
    opts.cache_dir = dir;
    opts.cache_config.ir_options |= IrOptResumeEntries;
    opts.hot_threshold = 1;
    opts.worker_threads = 2;
    const AotModuleKey key = MakeKey(0x5A);
    constexpr uint64_t kBase = 0x80400000ull;
    std::filesystem::create_directories(dir);
    AotRecipe recipe;
    recipe.key = key;
    recipe.codegen_id = opts.cache_config.codegen_id;
    recipe.codegen_version = opts.cache_config.codegen_version;
    recipe.entries.push_back({0, {}});
    assert(WriteRecipeFile(dir / RecipeFileName(key), recipe));
    std::atomic<uint32_t> in_compile{0};
    {
        AotBackgroundTier tier(opts, [&](const HotFunctionJob& job, AotEntry& out) -> bool {
            in_compile.fetch_add(1);
            // Both jobs are inside the compiler before either publishes
            const std::chrono::steady_clock::time_point limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (in_compile.load() < 2 && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
            out.module_offset = job.module_offset;
            out.code = EmitAddImmX64(job.from_recipe ? 5 : 6);
            out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 0, job.module_offset});
            out.resume_sites.push_back(AotResumeSite{0, 0, job.module_offset + 8});
            return true;
        });
        tier.RegisterModule(kBase, 0x1000, key);
        (void)tier.LookupOrProfile(kBase);
        tier.WaitIdle();
        assert(in_compile.load() == 2);
        assert(tier.Lookup(kBase) && tier.HasEntryOrResume(kBase + 8) && tier.Lookup(kBase + 8));
        assert(tier.InvalidateRange(kBase, 4) >= 1);
        assert(!tier.Lookup(kBase) && !tier.Lookup(kBase + 8) && !tier.HasEntryOrResume(kBase + 8));
        tier.Shutdown();
    }
    std::filesystem::remove_all(dir, ec);
    std::printf("PASS TestReplacedCopyDropsResumes\n");
}

int main() {
    TestReplacedCopyDropsResumes();
    TestPromotionExecuteAndSecondBoot();
    TestRecipeRebuild();
    {
        HotFunctionProfiler profiler(4, 64, 2, 8);
        profiler.RegisterModule(0x80000000, 0x20000, MakeKey(0x79));
        // One slot per shard. Saturate all shards with single-use PCs.
        for (uint64_t pc = 0x80000000; pc < 0x80001000; pc += 4) profiler.RecordCall(pc);
        assert(profiler.GetStats().functions_tracked == 64);
        constexpr uint64_t late = 0x80010000;
        for (unsigned i = 0; i < 7; ++i) assert(!profiler.RecordCall(late, true));
        profiler.InvalidateRange(late, 4);
        for (unsigned i = 0; i < 7; ++i) assert(!profiler.RecordCall(late, true));
        assert(profiler.RecordCall(late, true));
        for (unsigned i = 0; i < 16; ++i) assert(!profiler.RecordCall(late, true));
        assert(profiler.GetStats().functions_tracked == 64);
    }
    {
        HotFunctionProfiler profiler(64, 65536, 16);
        profiler.RegisterModule(0x80000000, 0x1000, MakeKey(0x78));
        for (unsigned i = 1; i < 16; ++i) assert(!profiler.RecordCall(0x80000000, true));
        assert(profiler.RecordCall(0x80000000, true));
        for (unsigned i = 1; i < 64; ++i) assert(!profiler.RecordCall(0x80000004));
        assert(profiler.RecordCall(0x80000004));
    }
    {
        AotDispatchTable table;
        const uint8_t bytes[3]{};
        const AotDispatchTable::Target a{0x80000000, bytes};
        const AotDispatchTable::Target b{a.pc + 65536, bytes + 1};
        const AotDispatchTable::Target c{a.pc + 4 * AotDispatchTable::kFastCount, bytes + 2};
        const std::atomic<const AotDispatchTable::Target*>* slots = static_cast<const std::atomic<const AotDispatchTable::Target*>*>(table.FastTable());
        table.Publish(a);
        table.Publish(b);
        assert(slots[0].load() == &a && slots[16384].load() == &b);
        table.Publish(c);
        const AotDispatchTable::Target d{c.pc + 4 * AotDispatchTable::kFastCount, bytes};
        table.Publish(d);
        table.Publish(c);
        assert(slots[0].load() == &a && a.next.load() == &c && c.next.load() == &d);
        assert(table.Size() == 4 && table.Lookup(d.pc) == bytes);
        table.Revoke(c.pc);
        assert(a.next.load() == &d && !table.Lookup(c.pc));
        table.Publish(c);
        table.Revoke(a.pc);
        assert(slots[0].load() == &d && d.next.load() == &c);
        assert(table.RevokeRange(c.pc, d.pc - c.pc + 1) == 2);
        assert(!slots[0].load() && table.Lookup(b.pc) == bytes + 1);
    }
    {
        // Only direct calls may bypass the dispatcher's entry poll.
        AotDispatchTable table;
        ExecutableArena arena(65536);
        uint64_t slot_data[2]{};
        AotSlotTable slots(slot_data);
        const uint8_t bytes[3]{};
        AotDispatchTable::Target fast{0x81000000, bytes};
        fast.fast_host = bytes + 1;
        const AotDispatchTable::Target normal{fast.pc + 4, bytes + 2};
        table.Publish(fast);
        table.Publish(normal);
        const uint32_t first = slots.GetOrAllocDirectSlot(fast.pc, arena, table);
        const uint32_t second = slots.GetOrAllocDirectSlot(normal.pc, arena, table);
        assert(first == 0 && second == 1);
        assert(table.Lookup(fast.pc) == bytes);
        assert(slot_data[first] == reinterpret_cast<uint64_t>(fast.fast_host));
        assert(slot_data[second] == reinterpret_cast<uint64_t>(normal.host));
        slots.UnbindTarget(fast.pc);
        assert(arena.Contains(reinterpret_cast<const void*>(slot_data[first])));
    }
    {
        // A resume adapter is no function boundary: the compiler must not link to it.
        AotDispatchTable table;
        const uint8_t bytes[2]{};
        AotDispatchTable::Target function{0x82000000, bytes};
        AotDispatchTable::Target adapter{function.pc + 0x40, bytes + 1};
        adapter.resume = true;
        table.Publish(function);
        table.Publish(adapter);
        assert(table.Lookup(adapter.pc) == bytes + 1 && table.LookupFunction(adapter.pc) == nullptr);
        assert(table.LookupFunction(function.pc) == bytes);
    }
    TestTrapLookupAfterInvalidation();
    TestCallerPatch();
    TestInvalidationDuringCompile();
    TestConcurrentDispatchAndPromotion();
    TestPlacedCodeReleasedFromHeap();
    // Regression: page-indexed InvalidateRange revokes overlapping multi-page entries without touching other pages,
    // and Shutdown() is idempotent and updates IsShutdown().
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_page_inval_test";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        BackgroundTierOptions opts;
        opts.cache_dir = dir;
        opts.hot_threshold = 2;
        opts.worker_threads = 1;
        opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 33, AbiId::OwnStrict, 0);
        AotBackgroundTier tier(opts, [](const HotFunctionJob& job, AotEntry& out) {
            out.module_offset = job.module_offset;
            out.entry_offset = 0;
            out.guest_inst_count = 4;
            out.code = {0x90, 0xC3};
            out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 1});
            if (job.module_offset == 0) {
                out.guest_ranges.push_back(AotCodeRange{0x3000, 128, 2});
            }
            return true;
        });
        assert(!tier.IsShutdown());
        tier.RegisterModule(0x80000000, 0x10000, MakeKey(0x99));
        for (int k = 0; k < 2; ++k) {
            (void)tier.LookupOrProfile(0x80000000);
            (void)tier.LookupOrProfile(0x80001000);
            (void)tier.LookupOrProfile(0x80002000);
        }
        tier.WaitIdle();
        assert(tier.Lookup(0x80000000) != nullptr);
        assert(tier.Lookup(0x80001000) != nullptr);
        assert(tier.Lookup(0x80002000) != nullptr);
        // 64-byte IC IVAU on page 3 revokes only 0x80000000 (whose second range is at +0x3000)
        assert(tier.InvalidateRange(0x80003040, 64) == 1);
        assert(tier.Lookup(0x80000000) == nullptr);
        assert(tier.Lookup(0x80001000) != nullptr);
        assert(tier.Lookup(0x80002000) != nullptr);
        // Non-overlapping 64-byte invalidation on page 5 revokes 0
        assert(tier.InvalidateRange(0x80005000, 64) == 0);
        assert(tier.Lookup(0x80001000) != nullptr);
        assert(tier.Lookup(0x80002000) != nullptr);
        tier.Shutdown();
        assert(tier.IsShutdown());
        tier.Shutdown();  // idempotent
        assert(tier.IsShutdown());
        std::filesystem::remove_all(dir, ec);
    }
    std::printf("ALL T7.2 AOT RUNTIME TESTS PASSED\n");
    return 0;
}
