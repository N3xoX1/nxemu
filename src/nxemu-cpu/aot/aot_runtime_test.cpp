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
#ifdef _WIN32
#include <windows.h>
#endif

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

#ifdef _WIN32
// On a busy PC a worker below normal priority may get no time for minutes. Fine while it compiles,
// not when a thread waits for it.
void TestWaiterRaisesWorker() {
    BackgroundTierOptions opts;
    opts.hot_threshold = 1;
    opts.worker_threads = 1;
    opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 33, AbiId::OwnStrict, 0);
    std::atomic<int> before{THREAD_PRIORITY_ERROR_RETURN}, during{THREAD_PRIORITY_ERROR_RETURN};
    AotBackgroundTier tier(opts, [&](const HotFunctionJob& job, AotEntry& out) {
        before = GetThreadPriority(GetCurrentThread());
        for (int i = 0; i < 5000 && GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_NORMAL; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        during = GetThreadPriority(GetCurrentThread());
        out.module_offset = job.module_offset;
        out.code = {0x90, 0xC3};
        return true;
    });
    tier.RegisterModule(0x80000000, 0x10000, MakeKey(0x9A));
    (void)tier.LookupOrProfile(0x80000000);
    while (before == THREAD_PRIORITY_ERROR_RETURN) std::this_thread::yield();
    tier.WaitIdle();
    assert(before == THREAD_PRIORITY_BELOW_NORMAL && during == THREAD_PRIORITY_NORMAL);
    assert(tier.Lookup(0x80000000) != nullptr);
}
#endif

// A game with many functions: every site is found, and few other addresses need the lock
void TestResumeFilter() {
    constexpr uint64_t kBase = 0x80000000, kSites = 200000, kStride = 20;
    ResumeFilter filter;
    assert(!filter.MayContain(kBase));
    for (uint64_t i = 0; i < kSites; ++i) filter.Insert(kBase + i * kStride);
    size_t wrong = 0;
    for (uint64_t i = 0; i < kSites; ++i) {
        assert(filter.MayContain(kBase + i * kStride));
        wrong += filter.MayContain(kBase + i * kStride + 8);
    }
    std::printf("resume filter: %.1f %% wrong hits with %llu sites\n", 100.0 * wrong / kSites,
                static_cast<unsigned long long>(kSites));
    assert(wrong < kSites * 15 / 100);
    filter.Clear();
    for (uint64_t i = 0; i < kSites; ++i) assert(!filter.MayContain(kBase + i * kStride));
}

// The functions of a big disk cache must not use up the tracking: what the cache lacks still has to compile
void TestBigCacheKeepsPromoting() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_big_cache_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    constexpr uint64_t kBase = 0x80000000;
    constexpr uint64_t kCached = 1024;
    constexpr uint32_t kTracked = 640;
    const CompileCallback compile = [](const HotFunctionJob& job, AotEntry& out) {
        out.module_offset = job.module_offset;
        out.guest_inst_count = 4;
        out.code = EmitAddImmX64(1);
        out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 0, job.module_offset});
        return true;
    };
    BackgroundTierOptions opts;
    opts.cache_dir = dir;
    opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, AbiId::OwnRecompAapcs, 0);
    opts.hot_threshold = 2;
    {
        AotBackgroundTier tier(opts, compile);
        tier.RegisterModule(kBase, 0x100000, MakeKey(0x51));
        for (uint64_t i = 0; i < 2 * kCached; ++i) (void)tier.LookupOrProfile(kBase + (i / 2) * 16);
        tier.WaitIdle();
        assert(tier.GetStats().compiled_ok == kCached);
    }
    opts.max_tracked = kTracked;
    AotBackgroundTier tier(opts, compile);
    assert(tier.RegisterModule(kBase, 0x100000, MakeKey(0x51)) == kCached);
    const auto compiles_after = [&](uint64_t pc, uint32_t calls) {
        for (uint32_t i = 0; i < calls; ++i) (void)tier.LookupOrProfile(pc);
        tier.WaitIdle();
        return tier.Lookup(pc) != nullptr;
    };
    for (uint64_t i = 0; i < 64; ++i) assert(compiles_after(kBase + 0x40000 + i * 16, 2));
    // Addresses seen once fill the tracking: a hot one takes the place of one of them
    for (uint64_t i = 0; i < 16 * kTracked; ++i) (void)tier.LookupOrProfile(kBase + 0x80000 + i * 4);
    const BackgroundTierStats full = tier.GetStats();
    assert(full.profiler.functions_tracked == kTracked);
    for (uint64_t i = 0; i < 64; ++i) assert(compiles_after(kBase + 0x50000 + i * 16, 64));
    tier.Shutdown();
    std::filesystem::remove_all(dir, ec);
    std::puts("PASS TestBigCacheKeepsPromoting");
}

// A call into another module relies on what the callee keeps. The cache holds the caller too, and the next
// start checks that against the callee it finds.
void TestCallerOfOtherModuleIsCached() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_other_module_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    constexpr uint64_t kLibrary = 0x80000000, kGame = 0x80100000, kSize = 0x10000;  // the callee is below
    constexpr uint64_t kLeaf = kLibrary + 0x1000, kCaller = kGame + 0x2000;
    AotCalleeSummary leaf{.gpr_read = 1, .gpr_written = 1, .host_gpr_clobbered = 0xF};
    leaf.flags = AotCalleeSummary::kValid;
    int callers = 0, leaves = 0;
    const CompileCallback compile = [&](const HotFunctionJob& job, AotEntry& out) {
        out.module_offset = job.module_offset;
        out.guest_inst_count = 4;
        out.code = {0x90, 0xC3};
        out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 0, 1});
        if (job.guest_pc == kLeaf) {
            out.summary = leaf;
            ++leaves;
        } else {
            if (const AotCalleeSummary callee = job.summary_of(kLeaf); callee.Valid()) out.summary_deps.push_back({kLeaf, callee});
            out.code = {0x48, 0x8B, 0x05, 0, 0, 0, 0, 0xC3};  // mov rax, [slot of the call]; ret
            out.slots.push_back(AotSlot{0, SlotKind::DirectCall, 0, kLeaf});
            out.relocations.push_back(AotRelocation{3, RelocKind::RipSlot, 0, 0, 0});
            ++callers;
        }
        return true;
    };
    BackgroundTierOptions opts;
    opts.cache_dir = dir;
    opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, AbiId::OwnRecompAapcs, 0);
    opts.hot_threshold = 1;
    opts.worker_threads = 1;
    const auto start = [&](bool changed, bool with_game = true, bool library_first = false) {
        callers = leaves = 0;
        if (changed) {
            for (const std::filesystem::directory_entry& file : std::filesystem::directory_iterator(dir)) {
                if (file.path().filename().string().starts_with("61")) std::filesystem::remove(file.path());
            }
        }
        AotBackgroundTier tier(opts, compile);
        if (with_game && !library_first) tier.RegisterModule(kGame, kSize, MakeKey(0x62), {}, true);
        tier.RegisterModule(kLibrary, kSize, MakeKey(0x61), {}, library_first);
        if (with_game && library_first) tier.RegisterModule(kGame, kSize, MakeKey(0x62));
        for (const uint64_t pc : {kLeaf, kCaller}) {
            (void)tier.LookupOrProfile(pc);
            tier.WaitIdle();
        }
        assert(tier.Lookup(kLeaf) && tier.LookupSummary(kLeaf).Valid() == leaf.Valid());
        assert(!leaf.Valid() || tier.LookupSummary(kLeaf) == leaf);
        if (!with_game) return;
        // The call of the caller goes to the callee, not back to the interpreter
        const uint8_t* const caller = tier.Lookup(kCaller);
        assert(caller);
        int32_t slot = 0;
        uint64_t target = 0;
        std::memcpy(&slot, caller + 3, sizeof(slot));
        std::memcpy(&target, caller + 7 + slot, sizeof(target));
        assert(target == reinterpret_cast<uint64_t>(tier.Lookup(kLeaf)));
    };
    start(false);
    assert(leaves == 1 && callers == 1);
    start(false);
    assert(leaves == 0 && callers == 0);
    leaf.gpr_written |= 2;
    start(true);  // the library now writes one more register: its caller is compiled again
    assert(leaves == 1 && callers == 1);
    start(false);
    assert(leaves == 0 && callers == 0);
    // Another game that uses the library compiles the callee again, now without a summary
    leaf = {};
    start(true, false);
    assert(leaves == 1 && callers == 0);
    start(false, true, true);  // the callee is there before the caller, which is compiled again
    assert(leaves == 0 && callers == 1);
    start(false, true, true);
    assert(leaves == 0 && callers == 0);
    std::filesystem::remove_all(dir, ec);
    std::puts("PASS TestCallerOfOtherModuleIsCached");
}

// More functions than any game, for a small limit: each hot one is still found, whatever else is called
void TestProfilerScales() {
    constexpr uint64_t kBase = 0x80000000, kSize = 0x40000000;
    constexpr uint32_t kCompiled = 1'000'000, kHot = 20'000, kLimit = 65'536;
    HotFunctionProfiler profiler(16, kLimit, 2);
    profiler.RegisterModule(kBase, kSize, MakeKey(0x52));
    const auto address = [](uint32_t group, uint32_t i) { return kBase + group * 0x10000000ull + i * 16ull; };
    const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < kCompiled; ++i) profiler.MarkCompiled(address(0, i));
    for (uint32_t i = 0; i < kCompiled; ++i) profiler.MarkFailed(address(1, i));
    assert(profiler.GetStats().functions_tracked == 0);
    uint32_t noise = 0, promoted = 0, calls = 0;
    for (; noise < 4 * kLimit; ++noise) (void)profiler.RecordCall(address(2, noise));
    assert(profiler.GetStats().functions_tracked == kLimit);
    // Each hot function is called once per round, with as many calls to addresses never seen again
    for (uint32_t round = 0; round < 64 && promoted < kHot; ++round) {
        for (uint32_t i = 0; i < kHot; ++i, ++calls) {
            promoted += profiler.RecordCall(address(3, i), true).has_value();
            (void)profiler.RecordCall(address(2, noise++));
        }
    }
    assert(promoted == kHot);
    assert(!profiler.RecordCall(address(1, 0), true) && profiler.GetStats().functions_tracked == kLimit);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::printf("PASS TestProfilerScales (%u calls, %.0f ms)\n", calls, seconds * 1000);
}

// Past the limit, the profiler forgets a failed function for each new one
void TestFailedFunctionsAreBounded() {
    constexpr uint64_t kBase = 0x80000000;
    constexpr uint32_t kFailed = 20'000, kLimit = 256;
    HotFunctionProfiler profiler(1, kLimit, 1);
    profiler.RegisterModule(kBase, 0x1000000, MakeKey(0x53));
    for (uint32_t i = 0; i < kFailed; ++i) {
        profiler.MarkFailed(kBase + i * 16ull);
        assert(!profiler.RecordCall(kBase + i * 16ull));
    }
    uint32_t remembered = 0;
    for (uint32_t i = 0; i < kFailed; ++i) {
        const uint64_t pc = kBase + i * 16ull;
        if (!profiler.RecordCall(pc)) ++remembered;
        else profiler.Forget(pc);
    }
    assert(remembered == kLimit);
    std::puts("PASS TestFailedFunctionsAreBounded");
}

int main() {
#ifdef _WIN32
    TestWaiterRaisesWorker();
#endif
    TestResumeFilter();
    TestReplacedCopyDropsResumes();
    TestPromotionExecuteAndSecondBoot();
    TestRecipeRebuild();
    TestBigCacheKeepsPromoting();
    TestCallerOfOtherModuleIsCached();
    TestProfilerScales();
    TestFailedFunctionsAreBounded();
    {
        HotFunctionProfiler profiler(4, 64, 3);
        profiler.RegisterModule(0x80000000, 0x20000, MakeKey(0x79));
        // One slot per shard. Saturate all shards with single-use PCs.
        for (uint64_t pc = 0x80000000; pc < 0x80001000; pc += 4) profiler.RecordCall(pc);
        assert(profiler.GetStats().functions_tracked == 64);
        constexpr uint64_t late = 0x80010000;
        for (unsigned i = 0; i < 2; ++i) assert(!profiler.RecordCall(late, true));
        profiler.InvalidateRange(late, 4);
        for (unsigned i = 0; i < 2; ++i) assert(!profiler.RecordCall(late, true));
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
        const AotDispatchTable::Target a{0x80000000, bytes, 0, nullptr, bytes};
        const AotDispatchTable::Target b{a.pc + 65536, bytes + 1, 0, nullptr, bytes + 1};
        const AotDispatchTable::Target c{a.pc + 4 * AotDispatchTable::kFastCount, bytes + 2, 0, nullptr, bytes + 2};
        const std::atomic<const AotDispatchTable::Target*>* slots = static_cast<const std::atomic<const AotDispatchTable::Target*>*>(table.FastTable());
        table.Publish(a);
        table.Publish(b);
        assert(slots[0].load() == &a && slots[16384].load() == &b);
        table.Publish(c);
        const AotDispatchTable::Target d{c.pc + 4 * AotDispatchTable::kFastCount, bytes, 0, nullptr, bytes};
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
        assert(table.Lookup(b.pc) == bytes + 1);
        // Compiled code compares the PC of a bucket without a null check: no guest PC that reads
        // an empty bucket may match it, not even 0 or 4.
        const size_t mask = AotDispatchTable::kFastCount - 1;
        for (size_t i = 0; i <= mask; ++i) {
            const AotDispatchTable::Target* node = slots[i].load();
            assert(node && (node == &b || (!node->host && !node->next.load() && ((node->pc >> 2) & mask) != i)));
        }
        assert(!table.Lookup(0) && !table.Lookup(4));
        table.Revoke(0);
        table.Revoke(4);
        table.Revoke(b.pc);
        assert(!table.Size() && slots[16384].load() && !slots[16384].load()->host && !table.Lookup(b.pc));
        table.Publish(b);
        table.Clear();
        assert(!table.Size() && slots[16384].load() && !table.Lookup(b.pc));
    }
    {
        // Only compiled callers may bypass the dispatcher's entry poll.
        AotDispatchTable table;
        ExecutableArena arena(65536);
        uint64_t slot_data[2]{};
        AotSlotTable slots(slot_data);
        const uint8_t bytes[3]{};
        AotDispatchTable::Target fast{0x81000000, bytes};
        fast.fast_host = bytes + 1;
        const AotDispatchTable::Target normal{fast.pc + 4, bytes + 2, 0, nullptr, bytes + 2};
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
        // Where an indirect call goes: enough rounds, one usual target, two (bimorphic), or several (megamorphic), and no slot left
        std::vector<uint64_t> slot_data(AotSlotTable::kMaxSlots);
        AotSlotTable slots(slot_data.data());
        const uint64_t none = reinterpret_cast<uint64_t>(AotDispatchTable::NoTarget());
        const AotDispatchTable::Target a{0x81000000, nullptr}, b{0x81000100, nullptr}, c{0x81000200, nullptr};
        const uint32_t one = slots.GetOrAllocTargetCell(0x1000, 0x900);
        const uint32_t bi = slots.GetOrAllocTargetCell(0x2000, 0x1F00);
        const uint32_t mega = slots.GetOrAllocTargetCell(0x3000, 0x4F00);
        assert(slots.GetOrAllocTargetCell(0x2000, 0x3F00) == bi && slot_data[one] == none);
        CallProfile settled;
        std::vector<uint64_t> owners;
        const auto rounds = [&](int count) {
            for (int k = 0; k < count; ++k) {
                slot_data[one] = reinterpret_cast<uint64_t>(k == 2 ? &b : &a);
                slot_data[bi] = reinterpret_cast<uint64_t>(k & 1 ? &b : &a);
                slot_data[mega] = reinterpret_cast<uint64_t>(k % 3 == 0 ? &a : (k % 3 == 1 ? &b : &c));
                slots.SampleTargets(settled, owners);
                assert(slot_data[one] == none);
            }
        };
        rounds(7);
        assert(slots.TakeTargets().empty() && settled.empty());
        slots.ForgetTargets(0x1000, 0x2004);
        rounds(7);
        assert(slots.TakeTargets().empty());
        slots.SampleTargets(settled, owners);  // nothing ran: no round
        assert(slots.TakeTargets().empty() && settled.empty());
        rounds(25);
        const CallProfile want_settled{
            {0x1000, CallProfileTargets{a.pc, 0}},
            {0x2000, CallProfileTargets{a.pc, b.pc}},
            {0x3000, CallProfileTargets{kSeveralTargets, 0}},
        };
        assert(settled == want_settled);
        assert((owners == std::vector<uint64_t>{0x1F00, 0x3F00, 0x4F00}));
        assert(slots.TakeTargets() == settled && slots.TakeTargets().empty());
        slot_data[one] = reinterpret_cast<uint64_t>(&a);
        slots.SampleTargets(settled, owners);
        assert(slot_data[one] != none);  // settled: left alone
        slots.UnbindAll();
        assert(slot_data[one] == none);
        uint32_t last = 0, shared = 0;
        for (uint64_t site = 0x10000; site < 0x10000 + 4 * AotSlotTable::kMaxSlots; site += 4) {
            last = shared;
            shared = slots.GetOrAllocTargetCell(site, site);
            if (shared == last) break;
        }
        assert(shared == last && shared != ~uint32_t{0} && shared != one && slots.GetOrAllocTargetCell(0x8, 0x8) == shared);
        assert(slots.GetOrAllocTargetCell(0x2000, 0x1F00) == bi);
        ExecutableArena arena(65536);
        AotDispatchTable table;
        assert(slots.GetOrAllocDirectSlot(0x5000, arena, table) != ~uint32_t{0});  // direct calls still have theirs
    }
    {
        // A resume adapter is no function boundary: the compiler must not link to it.
        AotDispatchTable table;
        const uint8_t bytes[2]{};
        AotDispatchTable::Target function{0x82000000, bytes, 0, nullptr, bytes};
        AotDispatchTable::Target adapter{function.pc + 0x40, bytes + 1, 0, nullptr, bytes + 1};
        adapter.resume = true;
        table.Publish(function);
        table.Publish(adapter);
        assert(table.Lookup(adapter.pc) == bytes + 1 && table.LookupFunction(adapter.pc) == nullptr);
        assert(table.LookupFunction(function.pc) == bytes);
    }
    TestTrapLookupAfterInvalidation();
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
    {
        // A slot made for a caller that relies on a summary only reaches code that keeps to it.
        AotDispatchTable table;
        ExecutableArena arena(65536);
        uint64_t slot_data[8]{};
        AotSlotTable slots(slot_data);
        const uint8_t bytes[2]{};
        const uint64_t pc = 0x83000000;
        const AotCalleeSummary narrow{1, 1, 0, 0, 7, 0, AotCalleeSummary::kValid};
        AotCalleeSummary wide = narrow;
        wide.host_gpr_clobbered = 15;
        const auto host = [](const uint8_t* p) { return reinterpret_cast<uint64_t>(p); };
        const uint32_t any = slots.GetOrAllocDirectSlot(pc, arena, table);
        const uint32_t strict = slots.GetOrAllocDirectSlot(pc, arena, table, narrow, {});
        assert(any != strict && slots.GetOrAllocDirectSlot(pc, arena, table, narrow, {}) == strict);
        const uint64_t stub = slot_data[any];
        assert(arena.Contains(reinterpret_cast<const void*>(stub)) && slot_data[strict] == stub);
        slots.BindTarget(pc, bytes, narrow);
        assert(slot_data[any] == host(bytes) && slot_data[strict] == host(bytes));
        slots.BindTarget(pc, bytes + 1, wide);
        assert(slot_data[any] == host(bytes + 1) && slot_data[strict] == stub);
        slots.BindTarget(pc, bytes, {});  // a resume adapter, or code without a summary
        assert(slot_data[any] == host(bytes) && slot_data[strict] == stub);
        slots.BindTarget(pc, bytes, narrow);
        assert(slot_data[strict] == host(bytes));
        slots.UnbindTarget(pc);
        assert(slot_data[any] == stub && slot_data[strict] == stub);
        // Allocated once the target is published
        AotDispatchTable::Target target{pc + 4, bytes, 0, nullptr, bytes};
        table.Publish(target);
        assert(slot_data[slots.GetOrAllocDirectSlot(target.pc, arena, table, narrow, narrow)] == host(bytes));
        AotCalleeSummary other = narrow;
        other.gpr_read = 0;
        assert(slot_data[slots.GetOrAllocDirectSlot(target.pc, arena, table, other, narrow)] != host(bytes));
    }
    // Callers of an invalidated callee stay, their calls wait for one that keeps to its summary.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_summary_inval_test";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        BackgroundTierOptions opts;
        opts.cache_dir = dir;
        opts.hot_threshold = 1;
        opts.worker_threads = 1;
        opts.cache_config = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 33, AbiId::OwnStrict, 0);
        constexpr uint64_t kBase = 0x80000000;
        constexpr uint64_t kLeaf = kBase + 0x1000;
        constexpr uint64_t kMid = kBase + 0x2000;
        constexpr uint64_t kTop = kBase + 0x3000;
        AotCalleeSummary leaf_sum{};
        leaf_sum.gpr_read = 1u << 0;
        leaf_sum.gpr_written = 1u << 0;
        leaf_sum.q_read = 0;
        leaf_sum.q_written = 0;
        leaf_sum.host_gpr_clobbered = 0x000Fu;
        leaf_sum.host_xmm_clobbered = 0;
        leaf_sum.flags = AotCalleeSummary::kValid | AotCalleeSummary::kNoFault;
        AotCalleeSummary mid_sum = leaf_sum;
        mid_sum.gpr_read |= 1u << 1;
        mid_sum.flags = AotCalleeSummary::kValid;
        const AotCalleeSummary first_leaf_sum = leaf_sum;
        std::atomic<int> compiled_mid{0}, mid_without_summaries{0};
        AotBackgroundTier tier(opts, [&](const HotFunctionJob& job, AotEntry& out) {
            out.module_offset = job.module_offset;
            out.entry_offset = 0;
            out.fast_entry_offset = 0;
            out.guest_inst_count = 4;
            out.code = {0x90, 0xC3};
            out.guest_ranges.push_back(AotCodeRange{job.module_offset, 16, 0, job.module_offset + 1});
            if (job.guest_pc == kLeaf) {
                out.summary = leaf_sum;
            } else if (job.guest_pc == kMid) {
                out.summary = mid_sum;
                ++compiled_mid;
                if (job.summary_of) out.summary_deps.push_back({kLeaf, first_leaf_sum});
                else ++mid_without_summaries;
            } else if (job.guest_pc == kTop) {
                out.summary_deps.push_back({kMid, mid_sum});
            }
            return true;
        });
        tier.RegisterModule(kBase, 0x10000, MakeKey(0xA2));
        // Publish bottom-up so each summary_dep verifies against the live callee summary.
        (void)tier.LookupOrProfile(kLeaf);
        tier.WaitIdle();
        assert(tier.Lookup(kLeaf) != nullptr && tier.LookupSummary(kLeaf) == leaf_sum);
        (void)tier.LookupOrProfile(kMid);
        tier.WaitIdle();
        assert(tier.Lookup(kMid) != nullptr && tier.LookupSummary(kMid) == mid_sum);
        (void)tier.LookupOrProfile(kTop);
        tier.WaitIdle();
        assert(tier.Lookup(kTop) != nullptr);
        const uint8_t* const mid = tier.Lookup(kMid);
        const uint8_t* const top = tier.Lookup(kTop);
        const auto publish_leaf = [&] {
            assert(tier.InvalidateRange(kLeaf, 4) == 1);
            assert(tier.Lookup(kLeaf) == nullptr && !tier.LookupSummary(kLeaf).Valid());
            assert(tier.Lookup(kMid) == mid && tier.Lookup(kTop) == top);
            compiled_mid = 0;
            (void)tier.LookupOrProfile(kLeaf);
            tier.WaitIdle();
            assert(tier.LookupSummary(kLeaf) == leaf_sum);
        };
        publish_leaf();
        assert(compiled_mid == 0);  // the same summary: nothing to do
        // One that clobbers more: the caller is compiled again. This one never adapts, so it is given up
        // after a few times and compiled once without any summary.
        leaf_sum.gpr_written |= 1u << 5;
        publish_leaf();
        assert(compiled_mid > 1 && compiled_mid < 10 && mid_without_summaries == 1);
        assert(tier.Lookup(kMid) != nullptr);
        tier.Shutdown();
        std::filesystem::remove_all(dir, ec);
    }
    std::printf("ALL T7.2 AOT RUNTIME TESTS PASSED\n");
    return 0;
}
