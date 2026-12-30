// SPDX-License-Identifier: GPL-2.0-or-later
// What a failure, another process or a full video memory may do to the shader cache and its background warmup.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <semaphore>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "common/durable_file.h"
#include "module_common/log.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/opcodes.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_video_core/memory_budget.h"
#include "yuzu_video_core/pipeline_cache_store.h"
#include "yuzu_video_core/renderer_vulkan/driver_pipeline_cache_io.h"
#include "yuzu_video_core/renderer_vulkan/native_pipeline_build_queue.h"
#include "yuzu_video_core/renderer_vulkan/progressive_pipeline_warmup.h"
#include "yuzu_video_core/shader_profile_context.h"

VideoSettings videoSettings{};

namespace Common::Log {
LogLevel g_classLevel[static_cast<uint8_t>(LogClass::Count)]{};
void FmtLogMessageImpl(LogClass, LogLevel, const char*, unsigned int, const char*, const char*,
                       const fmt::format_args&) {}
} // namespace Common::Log

namespace {

void Require(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        throw std::runtime_error("Lot 8 resilience failure at line " +
                                 std::to_string(where.line()));
    }
}

std::string ReadAllBytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    Require(bool(in));
    return std::string((std::istreambuf_iterator<char>(in)), {});
}

bool HasStagingSibling(const std::filesystem::path& path) {
    const std::string prefix{path.filename().string() + ".tmp"};
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(path.parent_path())) {
        if (entry.path().filename().string().starts_with(prefix)) {
            return true;
        }
    }
    return false;
}

VideoCommon::CacheStore::Record MakeSampleRecord(uint32_t seed) {
    std::string env(68, '\0');
    env[0] = 16; // code_size = 16 bytes (2 uint64_t words)
    env += std::string(16, static_cast<char>('A' + (seed % 26)));
    env += "metadata-" + std::to_string(seed);
    std::string key(64, 'K');
    key[0] = static_cast<char>(seed & 0xFFu);
    key[1] = static_cast<char>((seed >> 8) & 0xFFu);
    return VideoCommon::CacheStore::Record{{env}, key};
}

constexpr uint32_t Abi = 31;
const std::string Context(64, 'a');

void RemoveStore(const std::filesystem::path& path) {
    std::filesystem::remove(path);
    std::filesystem::path lock = path;
    lock += ".lock";
    std::filesystem::remove(lock);
    std::filesystem::path old = path;
    old += ".old";
    std::filesystem::remove_all(old);
    std::filesystem::remove_all(path.parent_path() / "versions");
}

// Eight loose records, so that Compact has something to rewrite.
std::string FillStore(const std::filesystem::path& path) {
    RemoveStore(path);
    for (uint32_t i = 0; i < 8; ++i) {
        VideoCommon::CacheStore::Append(path, Abi, MakeSampleRecord(i), nullptr, Context);
    }
    return ReadAllBytes(path);
}

bool Throws(const std::function<void()>& work) {
    try {
        work();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

void TestCompactFailures(const std::filesystem::path& path) {
    namespace CacheStore = VideoCommon::CacheStore;
    const std::string original{FillStore(path)};
    const auto fails = [&](const CacheStore::CompactHooks& hooks) {
        Require(Throws([&] { (void)CacheStore::Compact(path, Abi, 0, &hooks); }));
        Require(!HasStagingSibling(path));
        Require(ReadAllBytes(path) == original);
    };
    CacheStore::CompactHooks write;
    write.on_write = [](size_t written) {
        if (written > 16) {
            throw std::runtime_error("injected write failure");
        }
    };
    fails(write);
    CacheStore::CompactHooks commit;
    commit.on_commit = [] { throw std::runtime_error("injected commit failure"); };
    fails(commit);
    // The real replacement fails: its source is gone.
    CacheStore::CompactHooks replace;
    replace.on_replace = [](const std::filesystem::path& staging, const std::filesystem::path&) {
        Require(std::filesystem::remove(staging));
    };
    fails(replace);
#ifdef _WIN32
    // Windows refuses to replace a file that a reader keeps open.
    {
        const std::ifstream reader(path, std::ios::binary);
        Require(bool(reader));
        fails({});
    }
#endif
    // The writer goes on from the store it knew, then a real compaction works.
    CacheStore::Append(path, Abi, MakeSampleRecord(8), nullptr, Context);
#ifndef _WIN32
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    std::filesystem::path plain = path;
    plain += ".plain";
    { std::ofstream(plain) << "x"; }
    const std::filesystem::perms expected = std::filesystem::status(plain).permissions();
    std::filesystem::remove(plain);
#endif
    Require(CacheStore::Compact(path, Abi, 0));
#ifndef _WIN32
    Require(std::filesystem::status(path).permissions() == expected);
#endif
    Require(!HasStagingSibling(path));
    Require(CacheStore::Read(path, Abi).size() == 9);
    Require(CacheStore::ReadContext(path, Context).size() == 9);
    RemoveStore(path);
}

// Another process that appends between the last check and the replacement waits, and loses nothing.
void TestCompactAgainstAnotherProcess(const std::filesystem::path& program, const std::filesystem::path& path) {
    namespace CacheStore = VideoCommon::CacheStore;
    using Common::DurableFile::FileLock;
    const std::string original{FillStore(path)};
    std::filesystem::path lock_path = path;
    lock_path += ".lock";
    const std::filesystem::path started = path.parent_path() / "started";
    std::filesystem::remove(started);
    std::string command = "\"" + program.string() + "\" append \"" + path.string() + "\"";
#ifdef _WIN32
    command = "\"" + command + "\""; // cmd removes the outer ones.
#endif
    int result{-1};
    std::thread other;
    CacheStore::CompactHooks hooks;
    hooks.on_replace = [&](const std::filesystem::path&, const std::filesystem::path&) {
        Require(FileLock(lock_path, FileLock::Mode::Try).Busy());
        other = std::thread([&] { result = std::system(command.c_str()); });
        const std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::now() + std::chrono::seconds(30)};
        while (!std::filesystem::exists(started) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    };
    const bool compacted = CacheStore::Compact(path, Abi, 0, &hooks);
    other.join();
    Require(compacted && std::filesystem::remove(started));
    Require(result == 0);
    Require(CacheStore::Read(path, Abi).size() == 9);
    Require(CacheStore::ReadContext(path, Context).size() == 9);
    // This process sees what the other one wrote.
    CacheStore::Append(path, Abi, MakeSampleRecord(10), nullptr, Context);
    Require(CacheStore::Read(path, Abi).size() == 10);
    {
        // Compaction can wait for another load, unlike an append.
        const FileLock writing(lock_path, FileLock::Mode::Try);
        Require(!writing.Busy());
        Require(!CacheStore::Compact(path, Abi, 0));
    }
    Require(CacheStore::Compact(path, Abi, 0));
    RemoveStore(path);
}

int AppendAsAnotherProcess(const std::filesystem::path& path) {
    { std::ofstream(path.parent_path() / "started") << "x"; }
    VideoCommon::CacheStore::Append(path, Abi, MakeSampleRecord(9), nullptr, Context);
    return 0;
}

void TestDriverCachePermissions([[maybe_unused]] const std::filesystem::path& path) {
#ifndef _WIN32
    const std::filesystem::path file = path.parent_path() / "driver.bin";
    const std::string bytes(16, 'x');
    for (int save = 0; save < 2; ++save) {
        Vulkan::DriverPipelineCacheIO::SaveAtomically(file, bytes, 1, bytes);
        Require((std::filesystem::status(file).permissions() &
                 (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
                std::filesystem::perms::none);
    }
    std::filesystem::remove(file);
#endif
}

// An older build takes no lock: what it appends during a compaction must stay.
void TestCompactAgainstAnotherWriter(const std::filesystem::path& path) {
    namespace CacheStore = VideoCommon::CacheStore;
    const std::string original{FillStore(path)};
    CacheStore::Append(path, Abi, MakeSampleRecord(50));
    const std::string grown{ReadAllBytes(path)};
    { std::ofstream(path, std::ios::binary | std::ios::trunc) << original; }
    CacheStore::CompactHooks hooks;
    hooks.on_replace = [&](const std::filesystem::path&, const std::filesystem::path& target) {
        std::ofstream other(target, std::ios::binary | std::ios::app);
        other << grown.substr(original.size());
    };
    Require(Throws([&] { (void)CacheStore::Compact(path, Abi, 0, &hooks); }));
    Require(!HasStagingSibling(path));
    Require(CacheStore::Read(path, Abi).size() == 9);
    Require(CacheStore::Compact(path, Abi, 0));
    Require(CacheStore::Read(path, Abi).size() == 9);
    RemoveStore(path);
}

void TestStaleStaging(const std::filesystem::path& path) {
    (void)FillStore(path);
    const auto leave = [&](const char* suffix, std::chrono::hours age) {
        std::filesystem::path name = path;
        name += suffix;
        { std::ofstream(name) << "left behind"; }
        std::filesystem::last_write_time(name, std::filesystem::file_time_type::clock::now() - age);
        return name;
    };
    const std::filesystem::path fixed = leave(".tmp", std::chrono::hours(2));
    const std::filesystem::path unique = leave(".tmp.123.4", std::chrono::hours(2));
    const std::filesystem::path live = leave(".tmp.123.5", std::chrono::hours(0));
    const std::filesystem::path unrelated = leave(".tmpfile", std::chrono::hours(2));
    // Even when there is nothing to compact.
    Require(!VideoCommon::CacheStore::Compact(path, Abi, ~size_t{}));
    Require(!std::filesystem::exists(fixed) && !std::filesystem::exists(unique));
    Require(std::filesystem::remove(live) && std::filesystem::remove(unrelated));
    RemoveStore(path);
}

void TestRotation(const std::filesystem::path& path) {
    namespace CacheStore = VideoCommon::CacheStore;
    const std::string original{FillStore(path)};
    std::filesystem::path old = path;
    old += ".old";
    // A failed rotation must fail again, not append records of the new ABI to the old store.
    std::filesystem::create_directory(old);
    { std::ofstream(old / "keep") << "keep"; }
    for (int attempt = 0; attempt < 2; ++attempt) {
        Require(Throws([&] { CacheStore::Append(path, Abi + 1, MakeSampleRecord(100)); }));
        Require(ReadAllBytes(path) == original);
    }
    std::filesystem::remove_all(old);
    CacheStore::Append(path, Abi + 1, MakeSampleRecord(100));
    Require(CacheStore::Read(path, Abi + 1).size() == 1);
    Require(CacheStore::Read(old, Abi).size() == 8);
    // The backup of an earlier rotation is replaced.
    CacheStore::Append(path, Abi + 2, MakeSampleRecord(200));
    Require(CacheStore::Read(path, Abi + 2).size() == 1);
    Require(CacheStore::Read(old, Abi + 1).size() == 1);
    RemoveStore(path);
}

void TestPressureThreshold() {
    using VideoCommon::MemoryBudget;
    constexpr uint64_t MiB = 1024 * 1024;
    Require(!MemoryBudget::HoldsBackSpeculation(~uint64_t{}, 0)); // Unknown budget.
    Require(!MemoryBudget::HoldsBackSpeculation(0, 1));
    for (uint64_t budget = 1024 * MiB; budget <= 48 * 1024 * MiB; budget += 256 * MiB) {
        // The levels the caches had when each computed its own
        const int64_t local = static_cast<int64_t>(budget);
        const int64_t target = std::min<int64_t>(local, 4096 * MiB);
        const auto level = [&](int64_t vacancy, int64_t spacing, int64_t floor) {
            return static_cast<uint64_t>(std::max<int64_t>(std::min<int64_t>(local - vacancy, local - spacing * MiB), floor * MiB));
        };
        const MemoryBudget textures = MemoryBudget::From(budget, {.expected = 1149 * MiB, .critical = 1649 * MiB});
        const MemoryBudget buffers = MemoryBudget::From(budget, {.expected = 512 * MiB, .critical = 1024 * MiB});
        const uint64_t critical = level(2 * target / 10, 512, 1649);
        Require(textures.critical == critical && textures.expected == level(6 * target / 10, 1024, 1149));
        Require(buffers.critical == level(2 * target / 10, 512, 1024) &&
                buffers.expected == level(6 * target / 10, 1024, 512));
        Require(textures.minimum == static_cast<uint64_t>((local - target) / 2));
        Require(textures.emergency == std::max(critical, static_cast<uint64_t>(std::max<int64_t>(local - 256 * MiB, 0))));
        if (critical <= budget) {
            Require(MemoryBudget::HoldsBackSpeculation(critical, budget));
        }
        // But not while a third of a small budget, or 1.1 GiB, is still free.
        const uint64_t vacant = std::min<uint64_t>(budget / 3, 1127 * MiB);
        Require(!MemoryBudget::HoldsBackSpeculation(budget - vacant, budget));
    }
}

void TestUnifiedDeviceLimit() {
    using VideoCommon::MemoryBudget;
    constexpr uint64_t GiB = uint64_t{1} << 30;
    constexpr uint64_t MiB = uint64_t{1} << 20;
    for (uint64_t working_set = 2 * GiB; working_set <= 96 * GiB; working_set += 2 * GiB) {
        for (uint64_t scale : {uint64_t{1}, uint64_t{2}, uint64_t{4}}) {
            const uint64_t normal_u =
                MemoryBudget::UnifiedDeviceLimit(working_set, scale, false, true);
            const uint64_t aggr_u =
                MemoryBudget::UnifiedDeviceLimit(working_set, scale, true, true);
            const uint64_t normal_d =
                MemoryBudget::UnifiedDeviceLimit(working_set, scale, false, false);
            Require(normal_u >= 2 * GiB && normal_u <= working_set);
            Require(aggr_u >= normal_u && aggr_u <= working_set);
            Require(normal_d >= normal_u && normal_d <= working_set);
            // Unified memory keeps half the working set for the system unless clamped at 2 GiB.
            if (working_set >= 4 * GiB) {
                Require(normal_u <= working_set / 2);
                Require(aggr_u <= working_set / 2);
            }
        }
    }
    // At 16 GiB unified 1x normal, cap matches 3.5 GiB + 1 GiB = 4.5 GiB.
    Require(MemoryBudget::UnifiedDeviceLimit(16 * GiB, 1, false, true) == 4 * GiB + 512 * MiB);
    // Aggressive on 32 GiB unified 1x caps at 9 GiB.
    Require(MemoryBudget::UnifiedDeviceLimit(32 * GiB, 1, true, true) == 9 * GiB);
}

void TestDiscreteDeviceLimit() {
    using VideoCommon::MemoryBudget;
    constexpr uint64_t GiB = uint64_t{1} << 30;
    for (uint64_t card = 2 * GiB; card <= 48 * GiB; card += GiB / 2) {
        const uint64_t available = card - std::min(card / 8, GiB);
        uint64_t previous = 0;
        for (uint64_t scale : {uint64_t{1}, uint64_t{2}, uint64_t{4}}) {
            const uint64_t limit = MemoryBudget::DiscreteDeviceLimit(card, scale, false);
            Require(limit <= available && limit >= previous);
            // Never less than the fixed cap it replaces
            Require(limit >= std::min(available, (6 + scale) * GiB));
            Require(MemoryBudget::DiscreteDeviceLimit(card, scale, true) == available);
            previous = limit;
        }
    }
    Require(MemoryBudget::DiscreteDeviceLimit(8 * GiB, 1, false) == 7 * GiB);
    Require(MemoryBudget::DiscreteDeviceLimit(12 * GiB, 1, false) == 7 * GiB);
    Require(MemoryBudget::DiscreteDeviceLimit(24 * GiB, 1, false) == 11 * GiB + GiB / 2);
}

void TestReadbackWaits() {
    using VideoCommon::MemoryBudget;
    constexpr uint64_t MiB = uint64_t{1} << 20;
    for (uint64_t budget = 1024 * MiB; budget <= 48 * 1024 * MiB; budget += 256 * MiB) {
        const MemoryBudget levels =
            MemoryBudget::From(budget, {.expected = 512 * MiB, .critical = 1024 * MiB});
        Require(!levels.MayWaitForReadback(levels.critical - 1, true));
        Require(!levels.MayWaitForReadback(levels.critical - 1, false));
        Require(levels.MayWaitForReadback(levels.critical, false));
        Require(levels.MayWaitForReadback(levels.emergency, true));
        Require(levels.critical == levels.emergency ||
                !levels.MayWaitForReadback(levels.emergency - 1, true));
    }
}

void TestMemoryUsageAccount() {
    using VideoCommon::MemoryBudget;
    using VideoCommon::MemoryUsageAccount;
    constexpr uint64_t MiB = uint64_t{1} << 20;
    constexpr uint64_t GiB = uint64_t{1} << 30;

    // Driver-reported mode across all budget sizes: single count + post-eviction visibility.
    for (uint64_t budget = 1 * GiB; budget <= 48 * GiB; budget += 1 * GiB) {
        MemoryUsageAccount account;
        account.Configure(budget, true);
        Require(account.DeviceLimit() == budget);
        Require(account.DriverReportsUsage());
        const MemoryBudget tex_levels =
            MemoryBudget::From(budget, {.expected = 1149 * MiB, .critical = 1649 * MiB});

        // Setting software estimates does not double-count on top of driver usage.
        account.SetTextureBytes(500 * MiB);
        account.SetBufferBytes(300 * MiB);
        Require(account.BeginFrameDriverUsage(tex_levels.critical) == tex_levels.critical);
        Require(account.CurrentUsage() == tex_levels.critical);
        if (tex_levels.critical <= budget) {
            Require(account.HoldsBackSpeculation());
        }

        // Deferred eviction (driver sample did not drop yet): BufferCache immediately sees drop.
        const uint64_t deferred_after =
            account.FinishEvictionPass(tex_levels.critical, 400 * MiB);
        Require(deferred_after == tex_levels.critical - 400 * MiB);
        Require(account.CurrentUsage() == tex_levels.critical - 400 * MiB);

        // 100 MiB of them are free later in the frame: they are not subtracted a second time.
        Require(account.RecordDriverUsage(tex_levels.critical - 100 * MiB) ==
                tex_levels.critical - 400 * MiB);

        // Immediate eviction: driver already dropped by full evicted amount, never subtracted twice.
        MemoryUsageAccount immediate;
        immediate.Configure(budget, true);
        immediate.BeginFrameDriverUsage(tex_levels.critical);
        Require(immediate.FinishEvictionPass(tex_levels.critical - 400 * MiB, 400 * MiB) ==
                tex_levels.critical - 400 * MiB);

        // Partial immediate + partial deferred eviction.
        MemoryUsageAccount partial;
        partial.Configure(budget, true);
        partial.BeginFrameDriverUsage(tex_levels.critical);
        Require(partial.FinishEvictionPass(tex_levels.critical - 150 * MiB, 400 * MiB) ==
                tex_levels.critical - 400 * MiB);
        Require(partial.BeginFrameDriverUsage(tex_levels.critical - 400 * MiB) ==
                tex_levels.critical - 400 * MiB);
    }

    // The GPU frees what was evicted a few frames later: the same excess is not evicted again.
    {
        MemoryUsageAccount account;
        account.Configure(8 * GiB, true);
        account.BeginFrameDriverUsage(5 * GiB);
        Require(account.FinishEvictionPass(5 * GiB, 1 * GiB) == 4 * GiB);
        Require(account.BeginFrameDriverUsage(5 * GiB) == 4 * GiB);
        Require(account.FinishEvictionPass(5 * GiB, 512 * MiB) == 3 * GiB + 512 * MiB);
        Require(account.BeginFrameDriverUsage(4 * GiB) == 3 * GiB + 512 * MiB);
        Require(account.BeginFrameDriverUsage(3 * GiB + 512 * MiB) == 3 * GiB + 512 * MiB);
        Require(account.BeginFrameDriverUsage(4 * GiB) == 4 * GiB);
        // What the driver reports is what it holds, whatever was evicted
        account.FinishEvictionPass(4 * GiB, 1 * GiB);
        Require(!account.HoldsBackSpeculation(1 * GiB));
        Require(account.HoldsBackSpeculation(8 * GiB));
        Require(account.CurrentUsage() == 3 * GiB);
    }

    // New allocations hide the drop: an eviction does not count longer than its resources live.
    {
        MemoryUsageAccount account;
        account.Configure(8 * GiB, true);
        account.BeginFrameDriverUsage(5 * GiB);
        account.FinishEvictionPass(5 * GiB, 1 * GiB);
        for (uint32_t frame = 0; frame < 7; ++frame) {
            Require(account.BeginFrameDriverUsage(5 * GiB) == 4 * GiB);
        }
        Require(account.BeginFrameDriverUsage(5 * GiB) == 5 * GiB);
    }

    // Fallback mode (no driver usage): textures + buffers counted once and shared.
    MemoryUsageAccount fallback;
    fallback.Configure(4 * GiB, false);
    Require(!fallback.DriverReportsUsage());
    fallback.SetTextureBytes(2 * GiB);
    fallback.SetBufferBytes(1 * GiB);
    Require(fallback.CurrentUsage() == 3 * GiB);
    Require(fallback.HoldsBackSpeculation());
    // Texture GC evicts 1 GiB -> buffer cache and warmup immediately see 2 GiB.
    fallback.SetTextureBytes(1 * GiB);
    Require(fallback.CurrentUsage() == 2 * GiB);
    Require(!fallback.HoldsBackSpeculation());
}

void TestEvictionReuploadCounter() {
    using VideoCommon::EvictionReuploadCounter;
    EvictionReuploadCounter counter;
    Require(!counter.HasEvictions());
    Require(!counter.NoteExactUpload(0x1000, 4096));
    Require(!counter.NoteRangeUpload(0x1000, 4096));

    // Exact match for textures: adjacent overlap does not match, exact match counts once.
    counter.RecordEviction(0x10000, 65536);
    Require(counter.HasEvictions());
    Require(!counter.NoteExactUpload(0x10000, 32768));
    Require(!counter.NoteExactUpload(0x14000, 65536));
    Require(counter.NoteExactUpload(0x10000, 65536));
    Require(!counter.NoteExactUpload(0x10000, 65536));
    Require(!counter.HasEvictions());

    // Range match for buffers: coalesced upload catches evicted range once.
    counter.RecordEviction(0x50000, 16384);
    Require(counter.NoteRangeUpload(0x48000, 65536));
    Require(!counter.NoteRangeUpload(0x50000, 16384));
    const EvictionReuploadCounter::Stats stats = counter.GetStats();
    Require(stats.evictions == 2 && stats.evicted_bytes == 65536 + 16384);
    Require(stats.reuploads == 2 && stats.reuploaded_bytes == 65536 + 65536);

    // Ring wrap-around stays bounded and tracks the newest entries.
    counter.Reset();
    for (uint64_t i = 0; i < EvictionReuploadCounter::RingCapacity + 32; ++i) {
        counter.RecordEviction(0x100000 + i * 4096, 4096);
    }
    Require(counter.GetStats().evictions == EvictionReuploadCounter::RingCapacity + 32);
    // Oldest entry was overwritten; newest entry still matches.
    Require(!counter.NoteExactUpload(0x100000, 4096));
    Require(counter.NoteExactUpload(
        0x100000 + (EvictionReuploadCounter::RingCapacity + 31) * 4096, 4096));
}

template <class Predicate>
void WaitUntil(Predicate predicate, std::source_location where = std::source_location::current()) {
    const std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::now() +
                                                         std::chrono::seconds(30)};
    while (!predicate()) {
        Require(std::chrono::steady_clock::now() < deadline, where);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void TestWarmupUnderPressure() {
    using Result = Vulkan::ProgressivePipelineWarmup::DemandResult;
    Vulkan::NativePipelineBuildQueue queue(1);
    std::atomic<bool> pressured{false};
    std::atomic<uint32_t> builds[6]{};
    std::atomic<size_t> finished{};
    Vulkan::ProgressivePipelineWarmup warmup(
        queue, 6,
        [&](size_t index) {
            ++builds[index];
            if (index == 0) {
                pressured = true;
            }
            return true;
        },
        [&] { ++finished; },
        {[&] { return pressured.load(); }, std::chrono::milliseconds(5), std::chrono::hours(1)});
    // Admission reaches job 1 only once job 0 is complete, and waits there.
    WaitUntil([&] { return warmup.PressurePauses() >= 2; });
    std::vector<size_t> published;
    warmup.PublishReady([&](size_t index) { published.push_back(index); });
    Require(published == std::vector<size_t>{0});
    for (size_t index = 1; index < 6; ++index) {
        Require(builds[index] == 0);
    }
    // A draw takes the job admission waits on, and another one, without waiting for memory.
    Require(warmup.Demand(1, false) == Result::Runtime);
    Require(warmup.Demand(3, false) == Result::Runtime);
    Require(warmup.Demand(0, false) == Result::Complete);

    pressured = false;
    WaitUntil([&] { return finished == 6; });
    // The last job is counted after it is published to the owner.
    warmup.PublishReady([&](size_t index) { published.push_back(index); });
    Require(published == std::vector<size_t>{0, 2, 4, 5});
    for (size_t index = 0; index < 6; ++index) {
        Require(builds[index] == (index == 1 || index == 3 ? 0u : 1u));
    }
}

void TestWarmupEndsUnderLastingPressure() {
    Vulkan::NativePipelineBuildQueue queue(1);
    std::atomic<size_t> finished{};
    const std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
    const Vulkan::ProgressivePipelineWarmup warmup(
        queue, 4, [](size_t) { return true; }, [&] { ++finished; },
        {[] { return true; }, std::chrono::milliseconds(5), std::chrono::milliseconds(20)});
    WaitUntil([&] { return finished == 4; });
    // Each job waited its turn.
    Require(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(80));
    Require(warmup.PressurePauses() >= 4);
}

void TestWarmupStopUnderPressure() {
    Vulkan::NativePipelineBuildQueue queue(1);
    std::atomic<size_t> builds{};
    {
        // A wait of an hour: only Stop can end it.
        Vulkan::ProgressivePipelineWarmup warmup(
            queue, 4, [&](size_t) { ++builds; return true; }, {},
            {[] { return true; }, std::chrono::hours(1), std::chrono::hours(1)});
        WaitUntil([&] { return warmup.PressurePauses() == 1; });
    }
    Require(builds == 0);
    {
        // A failing query is not a reason to stop building.
        std::atomic<size_t> finished{};
        const Vulkan::ProgressivePipelineWarmup warmup(
            queue, 2, [](size_t) { return true; }, [&] { ++finished; },
            {[]() -> bool { throw std::runtime_error("query failure"); }});
        WaitUntil([&] { return finished == 2; });
        Require(warmup.PressurePauses() == 0);
    }
}

// The memory is asked without the lock: a slow frame seen meanwhile must still delay the build.
void TestSlowFrameDuringPressureCheck() {
    using Clock = Vulkan::ProgressivePipelineWarmup::Clock;
    Vulkan::NativePipelineBuildQueue queue(1);
    std::binary_semaphore asked{0}, answer{0};
    std::atomic<bool> first{true};
    std::atomic<Clock::rep> built_at{};
    Vulkan::ProgressivePipelineWarmup warmup(
        queue, 1,
        [&](size_t) {
            built_at = Clock::now().time_since_epoch().count();
            return true;
        },
        {},
        {[&] {
            if (first.exchange(false)) {
                asked.release();
                answer.acquire();
            }
            return false;
        }});
    asked.acquire();
    const Clock::time_point slow_frame = Clock::now();
    warmup.RecordFrame(slow_frame - std::chrono::milliseconds(50));
    warmup.RecordFrame(slow_frame);
    answer.release();
    WaitUntil([&] { return built_at != 0; });
    Require(Clock::time_point(Clock::duration(built_at.load())) - slow_frame >=
            std::chrono::milliseconds(150));
}

// A scaled texture and one that is not can meet in one draw: each coordinate must follow its own texture.
void TestRescalingPerResource() {
    using Shader::IR::Opcode;
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;
    program.stage = Shader::Stage::Compute;
    Shader::IR::Block* const block{block_pool.Create(inst_pool)};
    Shader::IR::IREmitter ir{*block};
    const auto fetch = [&](Shader::TextureType type, uint32_t descriptor) {
        Shader::IR::TextureInstInfo info{};
        info.type.Assign(type);
        info.descriptor_index.Assign(descriptor);
        const Shader::IR::Value coords{
            type == Shader::TextureType::Color3D
                ? ir.CompositeConstruct(ir.Imm32(4u), ir.Imm32(8u), ir.Imm32(1u))
                : ir.CompositeConstruct(ir.Imm32(4u), ir.Imm32(8u))};
        return &*block->PrependNewInst(block->end(), Opcode::ImageFetch,
                                       {ir.Imm32(0u), coords, {}, {}, {}}, info.raw);
    };
    const Shader::IR::Inst* const first{fetch(Shader::TextureType::Color2D, 0)};
    const Shader::IR::Inst* const second{fetch(Shader::TextureType::Color2D, 3)};
    const Shader::IR::Inst* const volume{fetch(Shader::TextureType::Color3D, 5)};
    program.blocks = {block};
    program.post_order_blocks = {block};

    videoSettings.resolution_info.active = true;
    videoSettings.resolution_info.up_scale = 3;
    videoSettings.resolution_info.down_shift = 1;
    videoSettings.resolution_info.up_factor = 1.5f;
    videoSettings.resolution_info.down_factor = 1.0f / 1.5f;
    Shader::Optimization::RescalingPass(program);

    const auto follows = [](const Shader::IR::Inst* image, uint32_t descriptor) {
        const Shader::IR::Inst* const coords{image->Arg(1).InstRecursive()};
        for (size_t axis = 0; axis < 2; ++axis) {
            const Shader::IR::Inst* const select{coords->Arg(axis).InstRecursive()};
            Require(select->GetOpcode() == Opcode::SelectU32);
            const Shader::IR::Inst* const scaled{select->Arg(0).InstRecursive()};
            Require(scaled->GetOpcode() == Opcode::IsTextureScaled);
            Require(scaled->Arg(0).U32() == descriptor);
            // Three halves when scaled, the coordinate of the game otherwise.
            Require(select->Arg(1).InstRecursive()->GetOpcode() == Opcode::ShiftRightArithmetic32);
            Require(select->Arg(2).IsImmediate() ||
                    select->Arg(2).InstRecursive()->GetOpcode() == Opcode::CompositeExtractU32x2);
        }
    };
    follows(first, 0);
    follows(second, 3);
    // A volume is never scaled.
    const Shader::IR::Inst* const volume_coords{volume->Arg(1).InstRecursive()};
    Require(volume_coords->GetOpcode() == Opcode::CompositeConstructU32x3);
    Require(volume_coords->Arg(0).IsImmediate());
}

} // namespace

int main(int argc, char** argv) try {
    if (argc == 3 && std::string(argv[1]) == "append") {
        return AppendAsAnotherProcess(argv[2]);
    }
    if (argc != 2) {
        return 2;
    }
    const std::filesystem::path store{argv[1]};
    std::filesystem::create_directories(store.parent_path());
    TestCompactAgainstAnotherProcess(argv[0], store);
    TestDriverCachePermissions(store);
    TestCompactFailures(store);
    TestCompactAgainstAnotherWriter(store);
    TestStaleStaging(store);
    TestRotation(store);
    TestPressureThreshold();
    TestUnifiedDeviceLimit();
    TestDiscreteDeviceLimit();
    TestReadbackWaits();
    TestMemoryUsageAccount();
    TestEvictionReuploadCounter();
    TestWarmupUnderPressure();
    TestWarmupEndsUnderLastingPressure();
    TestWarmupStopUnderPressure();
    TestSlowFrameDuringPressureCheck();
    TestRescalingPerResource();
    std::cout << "PASS: cache store failures, warmup under memory pressure, scale per resource\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
