// SPDX-License-Identifier: GPL-2.0-or-later

#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/dirty_flags.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/compute_command.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/shader_cache.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

VideoSettings videoSettings{};

namespace {

constexpr uint64_t BigPage = 0x10000;
constexpr DAddr ShaderDeviceBase = 0x100000;
constexpr DAddr ShaderCpuBase = 0x100000;
constexpr GPUVAddr ShaderGpuBase = 0x10000000;

constexpr uint32_t VertexOffset = 0x0;
constexpr uint32_t ComputeOffset = 0x4000;

constexpr uint64_t Sched = 0x001F8000FC0007E0ULL;
constexpr uint64_t ExitInst = 0xE30000000007000FULL;
constexpr uint64_t SelfBranch = 0xE2400FFFFF87000FULL;

uint32_t checks{};

void Check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        throw std::runtime_error(what);
    }
}

std::vector<uint64_t> MakeGraphicsProgram(uint32_t tag) {
    constexpr size_t HeaderWords = sizeof(Shader::ProgramHeader) / sizeof(uint64_t);
    std::vector<uint64_t> words(HeaderWords + 4, 0);
    Shader::ProgramHeader sph{};
    sph.common0.sph_type.Assign(1);
    sph.common0.version.Assign(3);
    sph.common0.shader_type.Assign(1);
    std::memcpy(words.data(), &sph, sizeof(sph));
    words[HeaderWords + 0] = Sched;
    words[HeaderWords + 1] = 0x0100000000000000ULL | (7ULL << 16) | (uint64_t{tag} << 20) | (0xFULL << 12);
    words[HeaderWords + 2] = ExitInst;
    words[HeaderWords + 3] = SelfBranch;
    return words;
}

std::vector<uint64_t> MakeComputeProgram(uint32_t tag) {
    return {
        Sched,
        0x0100000000000000ULL | (7ULL << 16) | (uint64_t{tag} << 20) | (0xFULL << 12),
        ExitInst,
        SelfBranch,
    };
}

class TestShaderCache final : public VideoCommon::ShaderCache {
public:
    using VideoCommon::ShaderCache::GraphicsEnvironments;

    explicit TestShaderCache(Tegra::MaxwellDeviceMemoryManager& device_memory_)
        : VideoCommon::ShaderCache(device_memory_) {}

    void Bind(Tegra::Engines::Maxwell3D& engine, Tegra::MemoryManager& memory,
              const VideoCommon::IR::DrawBlocks& draw) {
        maxwell3d = &engine;
        gpu_memory = &memory;
        ir_draw = &draw;
    }

    bool Refresh(std::array<uint64_t, 6>& hashes) {
        return RefreshStages(hashes);
    }

    void CollectEnvironments(GraphicsEnvironments& envs, const std::array<uint64_t, 6>& hashes) {
        GetGraphicsEnvironments(envs, hashes);
    }

    using VideoCommon::ShaderCache::ComputeShader;
};

struct Fixture {
    TestMemory physical;
    TestRasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::MemoryManager gpu{device, 32, 1ULL << 32};
    std::unique_ptr<uint64_t[]> maxwell3d_storage =
        std::make_unique<uint64_t[]>((sizeof(Tegra::Engines::Maxwell3D) + sizeof(uint64_t) - 1) / sizeof(uint64_t));
    Tegra::Engines::Maxwell3D& maxwell3d =
        *reinterpret_cast<Tegra::Engines::Maxwell3D*>(maxwell3d_storage.get());
    TestShaderCache cache{device};

    VideoCommon::IR::TargetsBlock targets{};
    VideoCommon::IR::ViewportsBlock viewports{};
    VideoCommon::IR::VertexBuffersBlock vertex_buffers{};
    VideoCommon::IR::ProgramsBlock programs{};
    VideoCommon::IR::RasterBlock raster{};
    VideoCommon::IR::DepthStencilBlock depth_stencil{};
    VideoCommon::IR::BlendBlock blend{};
    VideoCommon::IR::VertexInputBlock vertex_input{};
    VideoCommon::IR::ResourceTablesBlock resource_tables{};
    VideoCommon::IR::TransformFeedbackBlock transform_feedback{};
    VideoCommon::IR::ProgramTable program_table;
    VideoCommon::IR::DrawBlocks draw{};

    Fixture() {
        device.BindInterface(&rasterizer);
        const Core::Asid asid = device.RegisterProcess(&physical);
        device.Map(ShaderDeviceBase, ShaderCpuBase, 2 * BigPage, asid, true);
        gpu.BindRasterizer(&rasterizer);
        gpu.Map(ShaderGpuBase, ShaderDeviceBase, 2 * BigPage);

        draw.targets = &targets;
        draw.viewports = &viewports;
        draw.vertex_buffers = &vertex_buffers;
        draw.programs = &programs;
        draw.raster = &raster;
        draw.depth_stencil = &depth_stencil;
        draw.blend = &blend;
        draw.vertex_input = &vertex_input;
        draw.resource_tables = &resource_tables;
        draw.transform_feedback = &transform_feedback;
        draw.program_table = &program_table;

        programs.programs[1] = program_table.Handle({ShaderGpuBase, ShaderGpuBase + VertexOffset});
        cache.Bind(maxwell3d, gpu, draw);
        maxwell3d.dirty.flags[VideoCommon::Dirty::Shaders] = true;
    }

    void WriteProgram(uint32_t offset, const std::vector<uint64_t>& words) {
        std::memcpy(physical.bytes.data() + ShaderCpuBase + offset, words.data(),
                    words.size() * sizeof(uint64_t));
    }

    VideoCommon::IR::ComputeCommand MakeComputeCommand() const {
        VideoCommon::IR::ComputeCommand qmd{};
        qmd.program_base = ShaderGpuBase;
        qmd.program_start = ComputeOffset;
        return qmd;
    }
};

void TestGraphicsInvalidationKeepsInFlightShader() {
    Fixture f;
    const std::vector<uint64_t> first = MakeGraphicsProgram(0x1111);
    const std::vector<uint64_t> second = MakeGraphicsProgram(0x2222);
    f.WriteProgram(VertexOffset, first);

    std::array<uint64_t, 6> hashes{};
    Check(f.cache.Refresh(hashes), "initial RefreshStages succeeds");
    Check(hashes[1] != 0, "vertex stage hash is populated");

    std::weak_ptr<const std::vector<uint64_t>> weak_code;
    size_t expected_size = 0;
    {
        TestShaderCache::GraphicsEnvironments before;
        f.cache.CollectEnvironments(before, hashes);
        weak_code = before.envs[1].CachedProgram();
        expected_size = before.envs[1].CachedSizeBytes();
    }
    Check(!weak_code.expired(), "cached bytecode is alive before invalidation");

    // Simulate a CPU write invalidating the shader between RefreshStages and GetGraphicsEnvironments.
    f.cache.InvalidateRegion(ShaderDeviceBase + VertexOffset, 0x1000);
    Check(!weak_code.expired(), "in-flight graphics shader must stay alive after InvalidateRegion");

    {
        TestShaderCache::GraphicsEnvironments after;
        f.cache.CollectEnvironments(after, hashes);
        const std::shared_ptr<const std::vector<uint64_t>> code = after.envs[1].CachedProgram();
        Check(code != nullptr, "GetGraphicsEnvironments still returns cached bytecode");
        Check(after.envs[1].CachedSizeBytes() == expected_size, "cached size matches original");
        Check(code->size() >= first.size() - 1 && (*code)[first.size() - 3] == first[first.size() - 3],
              "cached bytecode content matches original program");
    }

    // Rewrite guest memory and verify the next RefreshStages observes stale state and releases the old shader.
    f.WriteProgram(VertexOffset, second);
    std::array<uint64_t, 6> next_hashes = hashes;
    Check(f.cache.Refresh(next_hashes), "next RefreshStages succeeds after invalidation");
    Check(next_hashes[1] != 0 && next_hashes[1] != hashes[1],
          "stale flag forces RefreshStages to pick up the updated program");
    Check(weak_code.expired(), "old graphics shader is released once RefreshStages replaces it");
}

void TestGraphicsBatchAndDelayedInvalidation() {
    Fixture f;
    const std::vector<uint64_t> first = MakeGraphicsProgram(0x3333);
    const std::vector<uint64_t> second = MakeGraphicsProgram(0x4444);
    f.WriteProgram(VertexOffset, first);

    std::array<uint64_t, 6> hashes{};
    Check(f.cache.Refresh(hashes), "RefreshStages succeeds for batch invalidation test");

    std::weak_ptr<const std::vector<uint64_t>> weak_first;
    {
        TestShaderCache::GraphicsEnvironments env;
        f.cache.CollectEnvironments(env, hashes);
        weak_first = env.envs[1].CachedProgram();
    }
    const std::array<std::pair<DAddr, size_t>, 1> ranges{{{ShaderDeviceBase + VertexOffset, 0x1000}}};
    f.cache.InvalidateRegions(ranges);
    Check(!weak_first.expired(), "in-flight graphics shader must stay alive after InvalidateRegions");

    f.WriteProgram(VertexOffset, second);
    Check(f.cache.Refresh(hashes), "RefreshStages reloads after InvalidateRegions");
    Check(weak_first.expired(), "first shader is released after reload");

    std::weak_ptr<const std::vector<uint64_t>> weak_second;
    {
        TestShaderCache::GraphicsEnvironments env;
        f.cache.CollectEnvironments(env, hashes);
        weak_second = env.envs[1].CachedProgram();
    }
    f.cache.OnCacheInvalidation(ShaderDeviceBase + VertexOffset, 0x1000);
    f.cache.SyncGuestHost();
    Check(!weak_second.expired(), "in-flight graphics shader must stay alive after SyncGuestHost");

    TestShaderCache::GraphicsEnvironments after;
    f.cache.CollectEnvironments(after, hashes);
    Check(after.envs[1].CachedProgram() != nullptr,
          "GetGraphicsEnvironments succeeds after OnCacheInvalidation + SyncGuestHost");
}

void TestComputeInvalidationKeepsReturnedShader() {
    Fixture f;
    const std::vector<uint64_t> prog = MakeComputeProgram(0x5555);
    f.WriteProgram(ComputeOffset, prog);
    const VideoCommon::IR::ComputeCommand qmd = f.MakeComputeCommand();

    using ComputeHandle = decltype(f.cache.ComputeShader(qmd));
    ComputeHandle shader = f.cache.ComputeShader(qmd);
    Check(shader != nullptr, "ComputeShader returns a shader");
    const uint64_t expected_hash = shader->unique_hash;
    const size_t expected_size = shader->size_bytes;
    const std::weak_ptr<const std::vector<uint64_t>> weak_code = shader->code;
    Check(!weak_code.expired(), "compute shader bytecode is alive before invalidation");

    f.cache.InvalidateRegion(ShaderDeviceBase + ComputeOffset, 0x1000);
    Check(!weak_code.expired(), "returned compute shader must stay alive after InvalidateRegion");
    Check(shader->unique_hash == expected_hash && shader->size_bytes == expected_size,
          "returned compute shader fields stay valid after invalidation");
    Check(shader->code != nullptr && shader->code->size() >= 2 && (*shader->code)[1] == prog[1],
          "returned compute shader bytecode stays valid after invalidation");

    shader = nullptr;
    Check(weak_code.expired(), "compute shader is released once caller drops its handle");
}

void TestConcurrentInvalidation() {
    Fixture f;
    f.WriteProgram(VertexOffset, MakeGraphicsProgram(0x7777));
    f.WriteProgram(ComputeOffset, MakeComputeProgram(0x8888));
    const VideoCommon::IR::ComputeCommand qmd = f.MakeComputeCommand();

    std::atomic<bool> stop{false};
    std::thread invalidator([&] {
        const std::array<std::pair<DAddr, size_t>, 2> ranges{{
            {ShaderDeviceBase + VertexOffset, 0x1000},
            {ShaderDeviceBase + ComputeOffset, 0x1000},
        }};
        uint32_t step = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            if ((step % 3) == 0) {
                f.cache.InvalidateRegion(ShaderDeviceBase + VertexOffset, 0x1000);
                f.cache.InvalidateRegion(ShaderDeviceBase + ComputeOffset, 0x1000);
            } else if ((step % 3) == 1) {
                f.cache.InvalidateRegions(ranges);
            } else {
                f.cache.OnCacheInvalidation(ShaderDeviceBase + VertexOffset, 0x1000);
                f.cache.OnCacheInvalidation(ShaderDeviceBase + ComputeOffset, 0x1000);
                f.cache.SyncGuestHost();
            }
            ++step;
        }
    });

    std::array<uint64_t, 6> hashes{};
    for (uint32_t iter = 0; iter < 4000; ++iter) {
        if (!f.cache.Refresh(hashes) || hashes[1] == 0) {
            stop.store(true, std::memory_order_relaxed);
            invalidator.join();
            Check(false, "RefreshStages succeeded under concurrent invalidation");
        }
        TestShaderCache::GraphicsEnvironments envs;
        f.cache.CollectEnvironments(envs, hashes);
        const std::shared_ptr<const std::vector<uint64_t>> vcode = envs.envs[1].CachedProgram();
        if (!vcode || vcode->empty()) {
            stop.store(true, std::memory_order_relaxed);
            invalidator.join();
            Check(false, "GetGraphicsEnvironments returned valid code under concurrent invalidation");
        }
        using ComputeHandle = decltype(f.cache.ComputeShader(qmd));
        ComputeHandle cshader = f.cache.ComputeShader(qmd);
        if (!cshader || !cshader->code || cshader->code->empty()) {
            stop.store(true, std::memory_order_relaxed);
            invalidator.join();
            Check(false, "ComputeShader returned valid code under concurrent invalidation");
        }
    }

    stop.store(true, std::memory_order_relaxed);
    invalidator.join();
    Check(true, "concurrent invalidation stress loop completed cleanly");
}

} // namespace

int main() {
    try {
        TestGraphicsInvalidationKeepsInFlightShader();
        TestGraphicsBatchAndDelayedInvalidation();
        TestComputeInvalidationKeepsReturnedShader();
        TestConcurrentInvalidation();
    } catch (const std::exception& e) {
        std::printf("FAILED: %s\n", e.what());
        return 1;
    }
    std::printf("shader_cache_lifetime: %u checks passed\n", checks);
    return 0;
}
