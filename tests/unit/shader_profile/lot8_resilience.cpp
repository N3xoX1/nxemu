// SPDX-License-Identifier: GPL-2.0-or-later
// Lot 8 targeted resilience & policy tests:
// - CacheStore::Compact failure injection (interrupted write, commit failure, replace failure)
// - Repeated ABI rotation over pre-existing .old backup
// - ProgressivePipelineWarmup VRAM/memory pressure gating, ready-artifact preservation,
//   live demand bypass, and clean resumption
// - RescalingPass dynamic per-resource scale preservation (#3384)

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/opcodes.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"
#include "yuzu_shader_recompiler/object_pool.h"
#include "yuzu_video_core/pipeline_cache_store.h"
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

VideoCommon::CacheStore::Record MakeSampleRecord(u32 seed) {
    std::string env(68, '\0');
    env[0] = 16; // code_size = 16 bytes (2 u64 words)
    env += std::string(16, static_cast<char>('A' + (seed % 26)));
    env += "metadata-" + std::to_string(seed);
    std::string key(64, 'K');
    key[0] = static_cast<char>(seed & 0xFFu);
    key[1] = static_cast<char>((seed >> 8) & 0xFFu);
    return VideoCommon::CacheStore::Record{{env}, key};
}

void TestCompactFailureInjection(const std::filesystem::path& base_path) {
    std::error_code ec;
    std::filesystem::remove(base_path, ec);
    const std::filesystem::path old_path{base_path.string() + ".old"};
    std::filesystem::remove(old_path, ec);
    std::filesystem::remove_all(base_path.parent_path() / "versions", ec);

    const std::string context(64, 'a');
    std::vector<std::string> ids;
    for (u32 i = 0; i < 8; ++i) {
        std::string id;
        VideoCommon::CacheStore::Append(base_path, 31, MakeSampleRecord(i), &id, context);
        ids.push_back(id);
    }
    const std::string original_bytes{ReadAllBytes(base_path)};
    Require(VideoCommon::CacheStore::Read(base_path, 31).size() == 8);
    Require(VideoCommon::CacheStore::ReadContext(base_path, context).size() == 8);

    // 1. Interrupted write mid-compaction
    {
        VideoCommon::CacheStore::CompactHooks hooks;
        hooks.on_write = [](size_t bytes_written) {
            if (bytes_written > 16) {
                throw std::runtime_error("injected write failure");
            }
        };
        bool threw{false};
        try {
            (void)VideoCommon::CacheStore::Compact(base_path, 31, 0, &hooks);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        Require(threw);
        Require(!HasStagingSibling(base_path));
        Require(ReadAllBytes(base_path) == original_bytes);
        Require(VideoCommon::CacheStore::Read(base_path, 31).size() == 8);
    }

    // 2. Commit / fsync failure before rename
    {
        VideoCommon::CacheStore::CompactHooks hooks;
        hooks.on_commit = [] { throw std::runtime_error("injected commit failure"); };
        bool threw{false};
        try {
            (void)VideoCommon::CacheStore::Compact(base_path, 31, 0, &hooks);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        Require(threw);
        Require(!HasStagingSibling(base_path));
        Require(ReadAllBytes(base_path) == original_bytes);
    }

    // 3. Atomic replace failure
    {
        VideoCommon::CacheStore::CompactHooks hooks;
        hooks.on_replace = [](const std::filesystem::path&, const std::filesystem::path&) {
            throw std::runtime_error("injected replace failure");
        };
        bool threw{false};
        try {
            (void)VideoCommon::CacheStore::Compact(base_path, 31, 0, &hooks);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        Require(threw);
        Require(!HasStagingSibling(base_path));
        Require(ReadAllBytes(base_path) == original_bytes);
    }

    // 4. Subsequent real Compact succeeds cleanly
    Require(VideoCommon::CacheStore::Compact(base_path, 31, 0));
    Require(!HasStagingSibling(base_path));
    Require(VideoCommon::CacheStore::Read(base_path, 31).size() == 8);
    Require(VideoCommon::CacheStore::ReadContext(base_path, context).size() == 8);

    // 5. Repeated ABI rotation over pre-existing .old backup
    VideoCommon::CacheStore::Append(base_path, 32, MakeSampleRecord(100));
    Require(VideoCommon::CacheStore::Read(base_path, 32).size() == 1);
    Require(VideoCommon::CacheStore::Read(old_path, 31).size() == 8);
    VideoCommon::CacheStore::Append(base_path, 33, MakeSampleRecord(200));
    Require(VideoCommon::CacheStore::Read(base_path, 33).size() == 1);
    Require(VideoCommon::CacheStore::Read(old_path, 32).size() == 1);

    std::filesystem::remove(base_path, ec);
    std::filesystem::remove(old_path, ec);
    std::filesystem::remove_all(base_path.parent_path() / "versions", ec);
}

void TestWarmupUnderPressure() {
    Vulkan::NativePipelineBuildQueue queue(1);
    std::atomic<bool> high_pressure{false};
    std::atomic<u32> built_mask{0};
    std::atomic<u32> build_counts[6]{};

    Vulkan::ProgressivePipelineWarmup warmup(
        queue, 6,
        [&](size_t index) -> bool {
            build_counts[index].fetch_add(1, std::memory_order_relaxed);
            built_mask.fetch_or(1u << static_cast<u32>(index), std::memory_order_release);
            if (index == 0) {
                high_pressure.store(true, std::memory_order_release);
            }
            return true;
        },
        {},
        [&]() -> bool { return high_pressure.load(std::memory_order_acquire); },
        std::chrono::milliseconds(15));

    // Wait for job 0 to complete and pressure pause to engage.
    const std::chrono::steady_clock::time_point deadline{
        std::chrono::steady_clock::now() + std::chrono::seconds(5)};
    while (((built_mask.load(std::memory_order_acquire) & 1u) == 0 ||
            warmup.PressurePauses() == 0) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    Require((built_mask.load(std::memory_order_acquire) & 1u) != 0);
    Require(warmup.PressurePauses() >= 1);

    // Job 0's completed artifact is preserved and publishable even while paused.
    std::vector<size_t> published;
    warmup.PublishReady([&](size_t index) { published.push_back(index); });
    Require(published.size() == 1 && published[0] == 0);

    // Speculative jobs 1..5 must remain unbuilt while under pressure.
    Require((built_mask.load(std::memory_order_acquire) & ~1u) == 0);

    // Live Demand() for job 3 bypasses speculative pause and hands ownership to runtime.
    const Vulkan::ProgressivePipelineWarmup::DemandResult demand_res{warmup.Demand(3, false)};
    Require(demand_res == Vulkan::ProgressivePipelineWarmup::DemandResult::Runtime);

    // Clear pressure: remaining queued jobs (1, 2, 4, 5) resume automatically.
    high_pressure.store(false, std::memory_order_release);
    warmup.NotifyPressureCleared();

    const u32 expected_mask{(1u << 0) | (1u << 1) | (1u << 2) | (1u << 4) | (1u << 5)};
    const std::chrono::steady_clock::time_point resume_deadline{
        std::chrono::steady_clock::now() + std::chrono::seconds(5)};
    while (built_mask.load(std::memory_order_acquire) != expected_mask &&
           std::chrono::steady_clock::now() < resume_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    Require(built_mask.load(std::memory_order_acquire) == expected_mask);
    Require(build_counts[0].load() == 1); // Never rebuilt
    Require(build_counts[3].load() == 0); // Owned by runtime

    warmup.PublishReady([&](size_t index) { published.push_back(index); });
    Require(published.size() == 5);
}

void TestRescalingDynamicScalePreservation() {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::IR::Program program;
    program.stage = Shader::Stage::Compute;

    Shader::IR::Block* const block{block_pool.Create(inst_pool)};
    Shader::IR::IREmitter ir{*block};
    Shader::IR::TextureInstInfo tex_info{};
    tex_info.type.Assign(Shader::TextureType::Color2D);
    tex_info.descriptor_index.Assign(0u);
    const Shader::IR::Value coords{ir.CompositeConstruct(ir.Imm32(4u), ir.Imm32(8u))};
    (void)block->PrependNewInst(block->end(), Shader::IR::Opcode::ImageFetch,
                                {ir.Imm32(0u), coords, {}, {}, {}}, tex_info.raw);
    program.blocks = {block};
    program.post_order_blocks = {block};

    videoSettings.resolution_info.active = true;
    videoSettings.resolution_info.up_scale = 2;
    videoSettings.resolution_info.down_shift = 0;
    videoSettings.resolution_info.up_factor = 2.0f;
    videoSettings.resolution_info.down_factor = 0.5f;

    Shader::Optimization::RescalingPass(program);

    size_t scale_checks{0};
    size_t selects{0};
    for (const Shader::IR::Inst& inst : block->Instructions()) {
        if (inst.GetOpcode() == Shader::IR::Opcode::IsTextureScaled) {
            ++scale_checks;
        } else if (inst.GetOpcode() == Shader::IR::Opcode::SelectU32) {
            ++selects;
        }
    }
    Require(scale_checks == 1);
    Require(selects >= 2);
}

} // namespace

int main(int argc, char** argv) try {
    if (argc != 2) {
        return 2;
    }
    TestCompactFailureInjection(argv[1]);
    TestWarmupUnderPressure();
    TestRescalingDynamicScalePreservation();
    std::cout << "PASS: Lot 8 cache-store resilience, pressure-gated warmup, and dynamic rescaling\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
