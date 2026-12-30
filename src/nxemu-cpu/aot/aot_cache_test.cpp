// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Standalone unit & stress test for T7.1 persistent AOT code cache.
// Release builds define NDEBUG: the checks below must still run.
#undef NDEBUG
#include "aot_cache_store.h"
#include "aot_recipe.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using namespace NxCpu::Aot;

namespace {

AotModuleKey MakeKey(uint8_t tag, uint64_t nso_hash) {
    AotModuleKey k;
    for (size_t i = 0; i < k.build_id.size(); ++i) {
        k.build_id[i] = static_cast<uint8_t>(tag + i * 7);
    }
    k.nso_hash = nso_hash;
    return k;
}

AotEntry MakeSampleEntry(uint64_t mod_off, size_t code_len) {
    AotEntry e;
    e.module_offset = mod_off;
    e.entry_offset = 16;
    e.fast_entry_offset = 24;
    e.guest_inst_count = 148;
    e.code.resize(code_len);
    for (size_t i = 0; i < code_len; ++i) {
        e.code[i] = static_cast<uint8_t>((i * 31 + mod_off) & 0xFF);
    }
    e.guest_ranges = {
        {mod_off, 256, 0, HashBytes64(&mod_off, sizeof(mod_off))},
        {mod_off + 0x1000, 128, 0, HashBytes64(&code_len, sizeof(code_len))},
    };
    e.slots = {
        {0, SlotKind::DirectCall, 0, mod_off + 0x400},
        {1, SlotKind::TailCall, 0, 0},
    };
    e.relocations = {
        {32, RelocKind::Rel32, 0, 0, -4},
    };
    e.trap_sites = {
        {48, 52, 0, 8, 3, 0, 16, 0},
        {64, 70, 5, 4, 6, 0, -8, 0x1234u},
    };
    e.resume_sites = {
        {80, 85, mod_off + 28},
    };
    e.exit_sites = {
        {96, 1, mod_off + 36},
    };
    e.unwind.prologue_size = 12;
    e.unwind.pushed_gpr_mask = 0xF000;
    e.unwind.frame_size = 0x28;
    e.unwind.saved_xmm_mask = 0x0FC0;
    e.unwind.platform_data = {0x01, 0x0C, 0x02, 0x00, 0x04, 0x42};
    return e;
}

void TestRoundTripAndMismatch() {
    AotCacheConfig cfg = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, AbiId::OwnRecompAapcs,
                                               IrOptFmaFusion | IrOptFastNan | IrOptHwWriteTrack | IrOptAapcsAbi);
    cfg.host_isa_flags = IsaSse42 | IsaAvx | IsaAvx2 | IsaFma | IsaBmi2;
    const AotModuleKey key = MakeKey(0x11, 0xDEADBEEFCAFEBABEull);

    std::vector<AotEntry> orig = {
        MakeSampleEntry(0x1000, 256),
        MakeSampleEntry(0x2000, 512),
        MakeSampleEntry(0x5000, 1024),
    };
    std::vector<uint8_t> blob;
    assert(SerializeModule(cfg, key, orig, blob));

    // Neither entry point may point one byte past the emitted code.
    AotEntry invalid = orig.front();
    std::vector<uint8_t> rejected;
    invalid.fast_entry_offset = invalid.CodeSize();
    assert(!SerializeModule(cfg, key, {invalid}, rejected));
    invalid.fast_entry_offset = 0;
    invalid.entry_offset = invalid.CodeSize();
    assert(!SerializeModule(cfg, key, {invalid}, rejected));

    // Exact match
    std::vector<AotEntry> loaded;
    LoadModuleStats stats{};
    assert(DeserializeModule(blob.data(), blob.size(), cfg, key, loaded, &stats));
    assert(stats.header_valid && stats.config_matched);
    assert(stats.entries_loaded == 3 && stats.entries_corrupt == 0);
    assert(loaded == orig);

    // Superset host ISA (e.g., AVX-512 host loading an AVX2 cache) MUST succeed
    AotCacheConfig superset_cfg = cfg;
    superset_cfg.host_isa_flags |= IsaAvx512F | IsaLzcnt;
    assert(DeserializeModule(blob.data(), blob.size(), superset_cfg, key, loaded, &stats));
    assert(loaded.size() == 3);

    // EVEX XMM pins need both DQ and VL, even on a host with AVX-512F.
    AotCacheConfig evex = superset_cfg;
    evex.host_isa_flags |= IsaAvx512DQ | IsaAvx512VL;
    std::vector<uint8_t> evex_blob;
    assert(SerializeModule(evex, key, orig, evex_blob));
    for (const HostIsaFlags missing : {IsaAvx512DQ, IsaAvx512VL}) {
        AotCacheConfig partial = evex;
        partial.host_isa_flags &= ~missing;
        assert(!DeserializeModule(evex_blob.data(), evex_blob.size(), partial, key, loaded, &stats));
        assert(stats.header_valid && !stats.config_matched);
    }

    // Subset host ISA (host lacks AVX2) MUST reject
    AotCacheConfig subset_cfg = cfg;
    subset_cfg.host_isa_flags &= ~IsaAvx2;
    assert(!DeserializeModule(blob.data(), blob.size(), subset_cfg, key, loaded, &stats));
    assert(stats.header_valid && !stats.config_matched);

    // Mismatched ABI / codegen version / NSO hash / build_id MUST reject
    AotCacheConfig bad_abi = cfg; bad_abi.abi_id = AbiId::OwnStrict;
    assert(!DeserializeModule(blob.data(), blob.size(), bad_abi, key, loaded));
    AotCacheConfig bad_ver = cfg; bad_ver.codegen_version = 2;
    assert(!DeserializeModule(blob.data(), blob.size(), bad_ver, key, loaded));
    AotCacheConfig other_build = cfg; other_build.build_hash = 0x1234;
    assert(!DeserializeModule(blob.data(), blob.size(), other_build, key, loaded));
    AotModuleKey bad_key = key; bad_key.nso_hash ^= 1;
    assert(!DeserializeModule(blob.data(), blob.size(), cfg, bad_key, loaded));
    AotModuleKey bad_bid = key; bad_bid.build_id[5] ^= 0x80;
    assert(!DeserializeModule(blob.data(), blob.size(), cfg, bad_bid, loaded));

    // Single-bit header corruption -> header_valid == false
    std::vector<uint8_t> corrupt_hdr = blob;
    corrupt_hdr[12] ^= 0x01;
    assert(!DeserializeModule(corrupt_hdr.data(), corrupt_hdr.size(), cfg, key, loaded, &stats));
    assert(!stats.header_valid);

    // Single-bit corruption inside a chunk -> its entries are skipped (the three small entries share one)
    std::vector<uint8_t> corrupt_entry = blob;
    corrupt_entry[blob.size() / 2] ^= 0x40;
    assert(DeserializeModule(corrupt_entry.data(), corrupt_entry.size(), cfg, key, loaded, &stats));
    assert(stats.entries_loaded == 0 && stats.entries_corrupt == 3);

    // Chunks are independent: corrupting the first of several only loses its own entries
    {
        std::vector<AotEntry> big = {MakeSampleEntry(0x1000, 1100000), MakeSampleEntry(0x4000, 64),
                                     MakeSampleEntry(0x8000, 1200000), MakeSampleEntry(0xC000, 128)};
        std::vector<uint8_t> chunked;
        assert(SerializeModule(cfg, key, big, chunked));
        assert(DeserializeModule(chunked.data(), chunked.size(), cfg, key, loaded, &stats));
        assert(stats.entries_loaded == 4 && stats.entries_corrupt == 0 && loaded == big);
        // A chunk closes once it passes 1 MiB: {#0}, {#1, #2}, {#3}
        chunked[88 + 20 + 100] ^= 0x10;  // inside the first chunk
        assert(DeserializeModule(chunked.data(), chunked.size(), cfg, key, loaded, &stats));
        assert(stats.entries_loaded == 3 && stats.entries_corrupt == 1);
        assert(loaded.size() == 3 && loaded[0] == big[1] && loaded[1] == big[2] && loaded[2] == big[3]);
    }

    // Compact tables keep extreme and unsorted values exactly
    {
        AotEntry x = MakeSampleEntry(0xFFFFFFFFFFFFF000ull, 64);
        x.guest_ranges = {{0xFFFFFFFFFFFFFF00ull, 0xFFFFFFFFu, 0xFFFFFFFFu, ~0ull}, {0, 4, 0, 1}, {0x1000, 8, 0, 2}};
        x.slots = {{0xFFFFFFFFu, SlotKind::TailCall, 0xFFFF, ~0ull}};
        x.relocations = {{60, RelocKind::RipSlot, 0xFFFF, 0xFFFFFFFFu, INT32_MIN}, {0, RelocKind::Abs64, 0, 0, INT32_MAX}};
        x.trap_sites = {{63, 0, 0xFF, 16, 15, 31, INT32_MIN, 0xFFFFFFFFu, 0xFFFFFFFFu}, {0, 63, 1, 1, 0, 0, INT32_MAX, 0, 0}};
        x.resume_sites = {{63, 0, ~0ull}, {0, 63, 0}};
        x.exit_sites = {{63, 0xFFFFFFFFu, ~0ull}, {0, 0, 0}};
        std::vector<uint8_t> xb;
        std::vector<AotEntry> xl;
        assert(SerializeModule(cfg, key, {x}, xb));
        assert(DeserializeModule(xb.data(), xb.size(), cfg, key, xl, &stats));
        assert(stats.entries_loaded == 1 && xl.size() == 1 && xl[0] == x);
        assert(xl[0].guest_ranges[0].reserved == 0xFFFFFFFFu && xl[0].relocations[0].reserved == 0xFFFF);
    }

    // Truncated buffers at every prefix length -> never crash
    for (size_t len = 0; len < std::min<size_t>(blob.size(), 256); len += 7) {
        std::vector<AotEntry> tmp;
        (void)DeserializeModule(blob.data(), len, cfg, key, tmp);
    }
    std::printf("[PASS] TestRoundTripAndMismatch\n");
}

void TestDiskLruAndInvalidation() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_t71_aot_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    const AotCacheConfig cfg = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, AbiId::OwnStrict, IrOptFmaFusion);
    const AotModuleKey key = MakeKey(0x42, 0x123456789ABCDEF0ull);

    // Cross multiple streaming boundaries and verify the wire format.
    {
        AotCacheStore store(dir, cfg, 64ull << 20);
        const AotModuleKey large = MakeKey(0x33, 995);
        AotEntry a = MakeSampleEntry(0x1000, 1100000);
        AotEntry b = MakeSampleEntry(0x4000, 1200000);
        store.Put(large, a);
        store.Put(large, b);
        assert(store.SaveModule(large));
        AotCacheConfig hle_cfg = cfg;
        hle_cfg.ir_options |= IrOptHleMem;
        AotCacheStore hle(dir, hle_cfg);
        assert(hle.ModulePath(large) != store.ModulePath(large));
        hle.Put(large, b);
        assert(hle.SaveModule(large));
        std::vector<uint8_t> expected;
        assert(SerializeModule(cfg, large, {b, a}, expected));
        std::ifstream in(store.ModulePath(large), std::ios::binary);
        const std::vector<uint8_t> saved((std::istreambuf_iterator<char>(in)), {});
        assert(saved == expected);
        in.close();
        LoadModuleStats stats{};
        AotCacheStore loaded(dir, cfg);
        assert(loaded.LoadModule(large, &stats));
        assert(stats.entries_loaded == 2 && stats.entries_corrupt == 0);
        assert(loaded.Get(large, 0x1000)->code == a.code);
        assert(loaded.Get(large, 0x4000)->code == b.code);
        std::filesystem::resize_file(store.ModulePath(large), saved.size() - 1);
        loaded.ClearAll();
        assert(loaded.LoadModule(large, &stats));
        assert(stats.entries_loaded == 1 && stats.entries_corrupt == 1);
        assert(!loaded.Get(large, 0x1000) && loaded.Get(large, 0x4000));
        AotCacheConfig stale = cfg;
        ++stale.codegen_version;
        AotCacheStore incompatible(dir, stale);
        assert(!incompatible.LoadModule(large, &stats));
        assert(stats.header_valid && !stats.config_matched && !stats.entries_loaded);
    }
    // 1. Save & reload across store instances
    {
        AotCacheStore store(dir, cfg, 64ull << 20);
        store.Put(key, MakeSampleEntry(0x1000, 1024));
        store.Put(key, MakeSampleEntry(0x3000, 2048));
        assert(store.SaveModule(key));
        // Overwrite atomically
        store.Put(key, MakeSampleEntry(0x6000, 512));
        assert(store.SaveModule(key));
    }
    {
        AotCacheStore store(dir, cfg, 64ull << 20);
        LoadModuleStats stats{};
        assert(store.LoadModule(key, &stats));
        assert(stats.entries_loaded == 3 && stats.entries_corrupt == 0);
        std::shared_ptr<const AotEntry> e = store.Get(key, 0x3000);
        assert(e && e->code.size() == 2048 && e->trap_sites.size() == 2);
        // Invalidate non-contiguous second guest range of 0x1000 (at 0x2000..0x2080)
        const size_t inv = store.InvalidateRange(key, 0x2010, 16);
        assert(inv == 1);
        assert(store.Get(key, 0x1000) == nullptr);
        assert(store.Get(key, 0x3000) != nullptr);
    }

    // 2. RAM LRU cap enforcement
    {
        const AotEntry e1 = MakeSampleEntry(0x1000, 4096);
        const AotEntry e2 = MakeSampleEntry(0x2000, 4096);
        const AotEntry e3 = MakeSampleEntry(0x3000, 4096);
        const size_t cap = e1.ApproxBytes() * 2 + 64;
        AotCacheStore store(dir, cfg, cap);
        store.Put(key, e1);
        store.Put(key, e2);
        // Touch e1 so e2 becomes LRU
        assert(store.Get(key, 0x1000) != nullptr);
        // Insert e3 -> must evict e2, keep e1 and e3
        store.Put(key, e3);
        assert(store.Get(key, 0x2000) == nullptr);
        assert(store.Get(key, 0x1000) != nullptr);
        assert(store.Get(key, 0x3000) != nullptr);
        const AotStoreStats st = store.GetStats();
        assert(st.evictions == 1 && st.resident_entries == 2 && st.resident_bytes <= cap);
    }

    std::filesystem::remove_all(dir, ec);
    std::printf("[PASS] TestDiskLruAndInvalidation\n");
}

void TestConcurrency() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_t71_aot_conc";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    const AotCacheConfig cfg = MakeDefaultHostConfig(CodegenId::OwnSsaV1, 1, AbiId::OwnRecompAapcs, IrOptFmaFusion);
    const AotModuleKey key = MakeKey(0x77, 0xFEEDFACE12345678ull);
    AotCacheStore store(dir, cfg, 1ull << 20);

    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 200; ++i) {
                const uint64_t off = 0x1000ull * static_cast<uint64_t>((t * 37 + i) % 64);
                store.Put(key, MakeSampleEntry(off, 256));
                (void)store.Get(key, off);
                if (i % 25 == 0) {
                    store.InvalidateRange(key, off, 64);
                }
            }
        });
    }
    std::thread saver([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            (void)store.SaveModule(key);
        }
    });
    for (std::thread& th : threads) th.join();
    stop.store(true, std::memory_order_relaxed);
    saver.join();

    assert(store.SaveModule(key));
    AotCacheStore reloaded(dir, cfg, 1ull << 20);
    LoadModuleStats stats{};
    assert(reloaded.LoadModule(key, &stats));
    assert(stats.header_valid && stats.config_matched && stats.entries_corrupt == 0);

    std::filesystem::remove_all(dir, ec);
    std::printf("[PASS] TestConcurrency (reloaded %u entries)\n", stats.entries_loaded);
}

}  // namespace

void TestRecipe() {
    AotRecipe r;
    r.key = MakeKey(0x5A, 0x0123456789ABCDEFull);
    r.codegen_id = CodegenId::OwnSsaV1;
    r.codegen_version = 46;
    for (uint64_t i = 0; i < 5000; ++i) {
        AotRecipeEntry e{0x1000 + i * 0x40 + (i % 7) * 4, {}};
        if (i % 9 == 0) e.checked_sites = {3, 17, 0xFFFFFFFFu};
        r.entries.push_back(e);
    }
    std::vector<uint8_t> bytes;
    assert(EncodeRecipe(r, bytes));
    const size_t recipe_bytes = bytes.size();
    AotRecipe back;
    assert(DecodeRecipe(bytes.data(), bytes.size(), back));
    assert(back.key == r.key && back.codegen_version == 46 && back.entries == r.entries);
    // Every flipped bit and every truncation is refused
    for (size_t i = 0; i < bytes.size(); i += 13) {
        std::vector<uint8_t> bad = bytes;
        bad[i] ^= 0x04;
        assert(!DecodeRecipe(bad.data(), bad.size(), back));
    }
    for (size_t len = 0; len < bytes.size(); len += 11) assert(!DecodeRecipe(bytes.data(), len, back));
    // Unsorted, duplicate or unaligned offsets are not written
    AotRecipe bad = r;
    std::swap(bad.entries[3], bad.entries[4]);
    assert(!EncodeRecipe(bad, bytes));
    bad = r;
    bad.entries[5].module_offset = bad.entries[4].module_offset;
    assert(!EncodeRecipe(bad, bytes));
    bad = r;
    bad.entries[0].module_offset |= 2;
    assert(!EncodeRecipe(bad, bytes));

    // Merge: union of functions; checks only from the same code generator
    AotRecipe a;
    a.key = r.key;
    a.codegen_version = 46;
    a.entries = {{0x100, {1}}, {0x200, {}}};
    AotRecipe b = a;
    b.entries = {{0x100, {2}}, {0x180, {5}}};
    assert(MergeRecipe(a, b));
    assert((a.entries == std::vector<AotRecipeEntry>{{0x100, {1, 2}}, {0x180, {5}}, {0x200, {}}}));
    assert(!MergeRecipe(a, b));
    AotRecipe old = b;
    old.codegen_version = 45;
    old.entries = {{0x100, {9}}, {0x300, {9}}};
    assert(MergeRecipe(a, old));
    assert((a.entries == std::vector<AotRecipeEntry>{{0x100, {1, 2}}, {0x180, {5}}, {0x200, {}}, {0x300, {}}}));
    AotRecipe other = old;
    other.key.nso_hash ^= 1;
    assert(!MergeRecipe(a, other) && a.entries.size() == 4);

    // Pack: several modules of one game version
    AotRecipePack pack;
    pack.title_id = 0x0100F2C0115B6000ull;
    pack.version = "1.2.1";
    pack.modules = {r, a};
    assert(EncodeRecipePack(pack, bytes));
    AotRecipePack pack_back;
    assert(DecodeRecipePack(bytes.data(), bytes.size(), pack_back));
    assert(pack_back.title_id == pack.title_id && pack_back.version == "1.2.1" && pack_back.modules.size() == 2);
    assert(pack_back.modules[1].entries == a.entries && pack_back.modules[0].key == r.key);
    bytes[bytes.size() / 2] ^= 1;
    assert(!DecodeRecipePack(bytes.data(), bytes.size(), pack_back));
    pack.version = std::string(32, 'x');
    assert(!EncodeRecipePack(pack, bytes));

    // Where indirect calls go: a newer format, used only when there is something to say
    AotRecipe t = r;
    t.targets = {{0x10, 0x400}, {0x14, static_cast<int64_t>(kSeveralTargets)}, {0x9000, -0x7FFF0000}};
    std::vector<uint8_t> plain;
    assert(EncodeRecipe(r, plain) && plain[8] == 1);
    assert(EncodeRecipe(t, bytes) && bytes[8] == 2);
    assert(DecodeRecipe(bytes.data(), bytes.size(), back) && back.entries == t.entries && back.targets == t.targets);
    for (size_t n = 0; n < bytes.size(); ++n) assert(!DecodeRecipe(bytes.data(), n, back));
    AotRecipe newer = r;
    newer.targets = {{0x14, 0x500}, {0x20, 0x600}};
    assert(MergeRecipe(newer, t));
    assert((newer.targets == std::vector<AotRecipeTarget>{{0x10, 0x400}, {0x14, 0x500}, {0x20, 0x600}, {0x9000, -0x7FFF0000}}));
    assert(!MergeRecipe(newer, t));
    t.targets[1].site_offset = 0x10;
    assert(!EncodeRecipe(t, bytes));

    // Recipe v3: bimorphic targets and hot_offsets
    {
        AotRecipe v3 = r;
        v3.targets = {{0x10, 0x400, 0}, {0x14, 0x500, 0x600}, {0x18, static_cast<int64_t>(kSeveralTargets), 0}};
        v3.hot_offsets = {0x1000, 0x1040, 0x4000};
        std::vector<uint8_t> v3_bytes;
        assert(EncodeRecipe(v3, v3_bytes) && v3_bytes[8] == 3);
        AotRecipe v3_back;
        assert(DecodeRecipe(v3_bytes.data(), v3_bytes.size(), v3_back));
        assert(v3_back.entries == v3.entries && v3_back.targets == v3.targets && v3_back.hot_offsets == v3.hot_offsets);
        for (size_t n = 0; n < v3_bytes.size(); ++n) assert(!DecodeRecipe(v3_bytes.data(), n, v3_back));
        // Merge hot_offsets union and bimorphic target updates
        AotRecipe v3_other = r;
        v3_other.targets = {{0x10, 0x400, 0x700}, {0x14, 0x500, 0x600}};
        v3_other.hot_offsets = {0x1040, 0x2000};
        assert(MergeRecipe(v3, v3_other));
        assert((v3.hot_offsets == std::vector<uint64_t>{0x1000, 0x1040, 0x2000, 0x4000}));
        assert(!MergeRecipe(v3, v3_other));
        // Unsorted hot_offsets refused
        AotRecipe bad_hot = v3;
        std::swap(bad_hot.hot_offsets[0], bad_hot.hot_offsets[1]);
        assert(!EncodeRecipe(bad_hot, v3_bytes));
    }

    // File: atomic write and read back, one name for every code generator
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxemu_aot_recipe_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const std::filesystem::path path = dir / RecipeFileName(r.key);
    assert(WriteRecipeFile(path, r));
    assert(ReadRecipeFile(path, back) && back.entries == r.entries);
    AotCacheStore store(dir, MakeDefaultHostConfig(CodegenId::OwnSsaV1, 46, AbiId::OwnStrict, 0));
    assert(store.RecipePath(r.key) == path);

    // Export one game version, import it in an empty cache, import again: nothing new
    a.key = MakeKey(0x6B, 0x42);
    assert(WriteRecipeFile(dir / RecipeFileName(a.key), a));
    const AotTitleManifest manifest{0x0100F2C0115B6000ull, "1.2.1", {r.key, a.key}};
    assert(UpdateTitleManifest(dir, manifest));
    assert(UpdateTitleManifest(dir, AotTitleManifest{manifest.title_id, "1.2.1", {r.key}}));
    AotTitleManifest read_back;
    assert(ReadTitleManifest(TitleManifestPath(dir, manifest.title_id, "1.2.1"), read_back));
    assert(read_back.version == "1.2.1" && read_back.modules == manifest.modules);
    assert(ListTitleManifests(dir).size() == 1);
    const std::filesystem::path pack_path = dir / "export" / "game.nxaotpack";
    assert(ExportRecipePack(dir, manifest.title_id, "1.2.1", pack_path) == r.entries.size() + a.entries.size());
    assert(ExportRecipePack(dir, manifest.title_id, "9.9.9", pack_path) == 0);
    const std::filesystem::path other_dir = dir / "other";
    AotRecipePack info;
    assert(ImportRecipePack(other_dir, pack_path, &info) == static_cast<int64_t>(r.entries.size() + a.entries.size()));
    assert(info.title_id == manifest.title_id && info.version == "1.2.1");
    assert(ImportRecipePack(other_dir, pack_path) == 0);
    assert(ImportRecipePack(dir / "third", pack_path, nullptr, 0x0100000000010000ull) == kImportOtherTitle);
    assert(!std::filesystem::exists(dir / "third"));
    assert(ReadRecipeFile(other_dir / RecipeFileName(a.key), back) && back.entries == a.entries);
    assert(ListTitleManifests(other_dir).size() == 1);
    {
        std::ofstream junk(dir / "junk.nxaotpack", std::ios::binary);
        junk << "not a pack";
    }
    assert(ImportRecipePack(other_dir, dir / "junk.nxaotpack") == -1);
    std::filesystem::remove_all(dir, ec);
    std::printf("[PASS] TestRecipe (%zu functions in %zu bytes)\n", r.entries.size(), recipe_bytes);
}

int main() {
    std::array<uint8_t, 65> text{};
    for (size_t i = 0; i < text.size(); ++i) text[i] = static_cast<uint8_t>(i);
    for (size_t n = 0; n <= text.size(); ++n) {
        AotModuleKey key = MakeModuleKey(text.data(), n, 0x80000000);
        assert(key == MakeModuleKey(text.data(), n, 0x80000000));
        for (size_t j = 0; j < n; ++j) {
            text[j] ^= 0x80;
            assert(key != MakeModuleKey(text.data(), n, 0x80000000));
            text[j] ^= 0x80;
        }
        assert(key != MakeModuleKey(text.data(), n, 0x90000000));
    }
    TestRoundTripAndMismatch();
    TestDiskLruAndInvalidation();
    TestConcurrency();
    TestRecipe();
    std::printf("ALL T7.1 AOT CACHE TESTS PASSED (host_arch=%u isa=0x%x)\n",
                static_cast<unsigned>(DetectHostArch()), DetectHostIsaFlags());
    return 0;
}
