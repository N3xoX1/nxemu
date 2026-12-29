// SPDX-License-Identifier: GPL-2.0-or-later
// The production Maxwell3D engine without a GPU: what the methods of the guest become for the
// rasterizer.
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "../fast_copy/fixture.h"
#include "video_settings.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/macro/macro.h"
#include "yuzu_video_core/macro/macro_hle.h"

VideoSettings videoSettings{};
// Parts of the video core the engine does not reach here ask for these
namespace Settings {
bool IsGpuCommandSynchronizationEnabled() {
    return false;
}
bool IsStrictComputeOrderingEnabled() {
    return false;
}
bool IsGpuThreadSplit() {
    return false;
}
bool IsGpuReadbackExact() {
    return true;
}
} // namespace Settings

namespace {
using namespace VideoCommon::IR;
using Tegra::Engines::Maxwell3D;
using Regs = Maxwell3D::Regs;
using Topo = Regs::PrimitiveTopology;

unsigned failures{};
void Check(bool ok, const char* label) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

/// Keeps what the engine asks for, in order
struct Recorder : TestRasterizer {
    struct Call {
        char kind; ///< d(raw), c(lear), q(uery), s(ync)
        DrawArgs args{};
        std::vector<uint8_t> indices;
        CullFace cull{};
        ClearCommand clear{};
    };
    std::vector<Call> calls;
    std::vector<std::pair<GPUVAddr, std::vector<uint8_t>>> uploads;
    const Maxwell3D* engine{};

    void Draw(bool is_indexed, uint32_t instance_count) override {
        const DrawBlocks& blocks = engine->IrFrontend().Blocks();
        const DrawCommand& command = blocks.command;
        Check(is_indexed == (command.args.indexed != 0) &&
                  instance_count == command.args.instance_count,
              "the draw call and its command differ");
        calls.push_back({'d', command.args,
                         {command.inline_indices.begin(), command.inline_indices.end()},
                         blocks.raster->cull_face});
    }
    void Clear(const ClearCommand& command) override {
        calls.push_back({.kind = 'c', .clear = command});
    }
    void Query(const QueryCommand&) override {
        calls.push_back({'q'});
    }
    void WaitForIdle() override {
        calls.push_back({'s'});
    }
    void AccelerateInlineToMemory(GPUVAddr address, size_t copy_size,
                                  std::span<const uint8_t> memory) override {
        uploads.push_back({address, {memory.begin(), memory.begin() + copy_size}});
    }
};

struct Engine {
    CopyFixture memory;
    Recorder recorder;
    Maxwell3D maxwell3d{memory.gpu};

    Engine() {
        maxwell3d.BindRasterizer(&recorder);
        recorder.engine = &maxwell3d;
    }
    void Write(uint32_t method, uint32_t value) {
        if (!maxwell3d.execution_mask[method]) {
            maxwell3d.method_sink.emplace_back(method, value);
            return;
        }
        maxwell3d.ConsumeSink();
        maxwell3d.CallMethod(method, value, true);
    }
    void Begin(Topo topology, Regs::Draw::InstanceId instance = Regs::Draw::InstanceId::First) {
        decltype(Regs::draw) draw{};
        draw.topology.Assign(topology);
        draw.instance_id.Assign(instance);
        Write(MAXWELL3D_REG_INDEX(draw.begin), draw.begin);
    }
    void End() {
        Write(MAXWELL3D_REG_INDEX(draw.end), 0);
    }
    void Vertices(uint32_t first, uint32_t count) {
        Write(MAXWELL3D_REG_INDEX(vertex_buffer.first), first);
        Write(MAXWELL3D_REG_INDEX(vertex_buffer.count), count);
    }
    void Indices(uint32_t first, uint32_t count) {
        Write(MAXWELL3D_REG_INDEX(index_buffer.first), first);
        Write(MAXWELL3D_REG_INDEX(index_buffer.count), count);
    }
    std::vector<Recorder::Call> Run() {
        maxwell3d.ConsumeSink();
        maxwell3d.DrainStream();
        return std::exchange(recorder.calls, {});
    }
};

using InstanceId = Regs::Draw::InstanceId;

void TestDraws() {
    Engine e;
    e.Write(MAXWELL3D_REG_INDEX(global_base_vertex_index), 5);
    e.Write(MAXWELL3D_REG_INDEX(global_base_instance_index), 6);
    e.Write(MAXWELL3D_REG_INDEX(index_buffer.start_addr_low), 0x4000);
    e.Write(MAXWELL3D_REG_INDEX(index_buffer.limit_addr_low), 0x4FFF);
    e.Write(MAXWELL3D_REG_INDEX(index_buffer.format),
            static_cast<uint32_t>(Regs::IndexFormat::UnsignedShort));
    e.Begin(Topo::Triangles);
    e.Vertices(3, 9);
    e.End();
    e.Begin(Topo::TriangleStrip);
    e.Indices(2, 30);
    e.End();
    // The indexed state lasts one draw
    e.Begin(Topo::Lines);
    e.End();
    std::vector<Recorder::Call> calls = e.Run();
    Check(calls.size() == 3, "three draws");
    if (calls.size() != 3) {
        return;
    }
    const DrawArgs& array = calls[0].args;
    Check(array.indexed == 0 && array.first == 3 && array.count == 9 && array.base_instance == 6 &&
              array.base_vertex == 0 && array.index_address == 0 && array.instance_count == 1 &&
              array.topology == Topology::Triangles,
          "array draw");
    const DrawArgs& indexed = calls[1].args;
    Check(indexed.indexed == 1 && indexed.first == 2 && indexed.count == 30 &&
              indexed.base_vertex == 5 && indexed.base_instance == 6 &&
              indexed.index_address == 0x4000 && indexed.index_limit == 0x4FFF &&
              indexed.index_format == IndexFormat::U16 &&
              indexed.topology == Topology::TriangleStrip,
          "indexed draw");
    Check(calls[2].args.indexed == 0 && calls[2].args.topology == Topology::Lines,
          "a draw after an indexed one is not indexed");

    // The packed methods
    Regs::IndexBufferSmall small{};
    small.first.Assign(7);
    small.count.Assign(12);
    small.topology.Assign(Topo::Points);
    e.Write(MAXWELL3D_REG_INDEX(index_buffer32_first), small.raw);
    calls = e.Run();
    Check(calls.size() == 1 && calls[0].args.first == 7 && calls[0].args.count == 12 &&
              calls[0].args.indexed == 1 && calls[0].args.topology == Topology::Points,
          "small indexed draw");

    // Indices in the commands
    e.Begin(Topo::Triangles);
    e.Write(MAXWELL3D_REG_INDEX(draw_inline_index), 0x01020304);
    e.Write(MAXWELL3D_REG_INDEX(draw_inline_index), 9);
    e.End();
    e.Begin(Topo::Triangles);
    e.Vertices(0, 3);
    e.End();
    calls = e.Run();
    Check(calls.size() == 2 && calls[0].args.count == 2 && calls[0].args.indexed == 1 &&
              calls[0].args.index_format == IndexFormat::U32 && calls[0].args.index_address == 0 &&
              calls[0].indices == std::vector<uint8_t>{4, 3, 2, 1, 9, 0, 0, 0},
          "inline indices");
    Check(calls.size() == 2 && calls[1].args.indexed == 0 && calls[1].indices.empty(),
          "inline indices outlived their draw");

    // They start at 0, whatever the last indexed draw used, and a draw that keeps the instance id
    // after them is not theirs
    e.Begin(Topo::Triangles);
    e.Indices(100, 6);
    e.End();
    e.Begin(Topo::Triangles);
    for (const uint32_t index : {0u, 1u, 2u}) {
        e.Write(MAXWELL3D_REG_INDEX(draw_inline_index), index);
    }
    e.End();
    e.Begin(Topo::Triangles, InstanceId::Unchanged);
    e.Vertices(7, 9);
    e.End();
    calls = e.Run();
    Check(calls.size() == 3 && calls[0].args.first == 100 && calls[0].args.count == 6,
          "an indexed draw starts at the first index of the registers");
    Check(calls.size() == 3 && calls[1].args.first == 0 && calls[1].args.count == 3 &&
              calls[1].indices.size() == 3 * sizeof(uint32_t),
          "inline indices start at the first index of the registers");
    Check(calls.size() == 3 && calls[2].args.indexed == 0 && calls[2].args.first == 7 &&
              calls[2].args.count == 9,
          "a vertex draw after inline indices is one of them");

    // A register replaces the topology
    e.Write(MAXWELL3D_REG_INDEX(primitive_topology_control),
            static_cast<uint32_t>(Regs::PrimitiveTopologyControl::UseSeparateState));
    e.Write(MAXWELL3D_REG_INDEX(topology_override),
            static_cast<uint32_t>(Regs::PrimitiveTopologyOverride::LineStrip));
    e.Begin(Topo::Triangles);
    e.End();
    calls = e.Run();
    Check(calls.size() == 1 && calls[0].args.topology == Topology::LineStrip, "topology override");
}

void TestInstances() {
    Engine e;
    e.Vertices(0, 3);
    const auto instances = [&e](uint32_t more) {
        e.Begin(Topo::Triangles);
        for (uint32_t i = 0; i < more; ++i) {
            e.Begin(Topo::Triangles, InstanceId::Subsequent);
            e.End();
        }
    };
    instances(3);
    Check(e.Run().empty(), "instances are counted until something ends them");
    e.Begin(Topo::Triangles);
    std::vector<Recorder::Call> calls = e.Run();
    Check(calls.size() == 1 && calls[0].args.instance_count == 4, "the next draw ends the instances");
    e.End();
    e.Run();

    // A clear must not erase before them what they draw, and nothing draws them again
    instances(1);
    e.Write(MAXWELL3D_REG_INDEX(clear_surface), 1);
    e.Begin(Topo::Triangles);
    calls = e.Run();
    Check(calls.size() == 2 && calls[0].kind == 'd' && calls[0].args.instance_count == 2 &&
              calls[1].kind == 'c' && calls[1].clear.depth,
          "pending instances draw before a clear, once");

    // They belong to the condition of their own draws
    instances(1);
    e.Write(MAXWELL3D_REG_INDEX(render_enable_override),
            static_cast<uint32_t>(Regs::RenderEnable::Override::NeverRender));
    e.Begin(Topo::Triangles);
    e.End();
    e.Write(MAXWELL3D_REG_INDEX(clear_surface), 1);
    calls = e.Run();
    Check(calls.size() == 1 && calls[0].args.instance_count == 2,
          "pending instances draw before the condition changes, and nothing after it");
    e.Write(MAXWELL3D_REG_INDEX(render_enable_override),
            static_cast<uint32_t>(Regs::RenderEnable::Override::AlwaysRender));
    e.Begin(Topo::Triangles);
    e.End();
    Check(e.Run().size() == 1, "draws run again");

    // Each of these methods draws its instance
    decltype(Regs::vertex_array_instance_first) array{};
    array.topology.Assign(Topo::Triangles);
    array.start.Assign(1);
    array.count.Assign(6);
    e.Write(MAXWELL3D_REG_INDEX(vertex_array_instance_first), std::bit_cast<uint32_t>(array));
    e.Write(MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent), std::bit_cast<uint32_t>(array));
    e.Begin(Topo::Triangles);
    calls = e.Run();
    Check(calls.size() == 2 && calls[0].args.base_instance == 0 && calls[1].args.base_instance == 1 &&
              calls[1].args.instance_count == 1 && calls[1].args.count == 6,
          "array instances");
}

/// The state of each draw is the one of the registers when the guest asked for it
void TestStateOrder() {
    Engine e;
    e.Vertices(0, 3);
    e.Write(MAXWELL3D_REG_INDEX(gl_cull_test_enabled), 1);
    const std::array faces{Regs::CullFace::Front, Regs::CullFace::Back,
                           Regs::CullFace::FrontAndBack};
    for (const Regs::CullFace face : faces) {
        e.Write(MAXWELL3D_REG_INDEX(gl_cull_face), static_cast<uint32_t>(face));
        e.Begin(Topo::Triangles);
        e.End();
        e.Write(MAXWELL3D_REG_INDEX(wait_for_idle), 0);
        e.Write(MAXWELL3D_REG_INDEX(report_semaphore.query), 0);
    }
    const std::vector<Recorder::Call> calls = e.Run();
    Check(calls.size() == 9 && calls[0].kind == 'd' && calls[1].kind == 's' && calls[2].kind == 'q',
          "commands keep their order");
    if (calls.size() == 9) {
        Check(calls[0].cull != calls[3].cull && calls[3].cull != calls[6].cull &&
                  calls[0].cull != calls[6].cull,
              "a draw used the state of another one");
    }
}

/// Constant buffer writes land in guest memory, inline uploads go to the rasterizer
void TestMemoryWrites() {
    Engine e;
    constexpr GPUVAddr address = CopyFixture::Destination;
    e.Write(MAXWELL3D_REG_INDEX(const_buffer.size), 0x1000);
    e.Write(MAXWELL3D_REG_INDEX(const_buffer.address_low), static_cast<uint32_t>(address));
    e.Write(MAXWELL3D_REG_INDEX(const_buffer.offset), 0x20);
    const std::array<uint32_t, 3> words{1, 2, 3};
    e.maxwell3d.ConsumeSink();
    e.maxwell3d.CallMultiMethod(MAXWELL3D_REG_INDEX(const_buffer.buffer), words.data(), 3, 3);
    e.Write(MAXWELL3D_REG_INDEX(const_buffer.buffer), 4);
    e.Run();
    std::array<uint32_t, 4> data{};
    e.memory.gpu.ReadBlockUnsafe(address + 0x20, data.data(), sizeof(data));
    Check(data == std::array<uint32_t, 4>{1, 2, 3, 4}, "constant buffer data");

    // The registers may change before the data of an upload is complete
    e.Write(MAXWELL3D_REG_INDEX(upload.line_length_in), 8);
    e.Write(MAXWELL3D_REG_INDEX(upload.line_count), 1);
    e.Write(MAXWELL3D_REG_INDEX(upload.dest.address_low), static_cast<uint32_t>(address) + 0x100);
    e.Write(MAXWELL3D_REG_INDEX(launch_dma), 1);
    e.Write(MAXWELL3D_REG_INDEX(upload.dest.address_low), 0);
    e.Write(MAXWELL3D_REG_INDEX(inline_data), 21);
    e.Write(MAXWELL3D_REG_INDEX(inline_data), 22);
    e.Run();
    Check(e.recorder.uploads.size() == 1 && e.recorder.uploads[0].first == address + 0x100 &&
              e.recorder.uploads[0].second == std::vector<uint8_t>{21, 0, 0, 0, 22, 0, 0, 0},
          "inline upload");
}

constexpr uint64_t MultiDrawIndexedIndirectCount = 0x3F5E74B9C9A50164ULL;
constexpr uint64_t SelectConstBuffer = 0xD7333D26E0A93EDEULL;

/// An indirect multi draw moves the constant buffer offset only when it writes a draw index
void TestMultiDrawOffset() {
    constexpr uint32_t offset = MAXWELL3D_REG_INDEX(const_buffer.offset);
    constexpr uint32_t after_index = 0x648 + sizeof(uint32_t);
    const auto offset_after = [](std::vector<uint32_t> parameters, bool gpu_written) {
        Engine e;
        const std::unique_ptr<Tegra::CachedMacro> macro =
            Tegra::HLEMacro{e.maxwell3d}.GetHLEProgram(MultiDrawIndexedIndirectCount);
        e.Write(offset, 0x20);
        e.maxwell3d.ConsumeSink();
        if (gpu_written) {
            // More parameters are to come: the call keeps the state of these
            e.maxwell3d.current_dirty = true;
            const uint32_t count = static_cast<uint32_t>(parameters.size());
            e.maxwell3d.CallMultiMethod(0xE00, parameters.data(), count, count + 1);
        }
        e.maxwell3d.FrontHLEMacro(macro.get(), parameters, 0);
        return e.maxwell3d.GetFrontRegisterValue(offset);
    };
    for (const Topo topology : {Topo::Triangles, Topo::Quads}) {
        const uint32_t raw = static_cast<uint32_t>(topology);
        Check(offset_after({0, 1, raw, 0, 0, 3, 1, 0, 0, 0}, false) == 0x20,
              "a multi draw of zero draws moved the constant buffer offset");
        Check(offset_after({1, 1, raw, 0, 4, 3, 1, 0, 0, 0}, false) == 0x20,
              "a multi draw of an empty range moved the constant buffer offset");
        Check(offset_after({0, 1, raw, 0, 1, 3, 1, 0, 0, 0}, false) == after_index,
              "a multi draw left the constant buffer offset");
        Check(offset_after({0, 1, raw, 0, 0, 3, 1, 0, 0, 0}, true) == after_index,
              "an old draw count was used for the constant buffer offset");
    }
}

/// Guest values never make the macros read past their parameters or registers
void TestMacroBounds() {
    Engine e;
    const Tegra::HLEMacro macros{e.maxwell3d};
    const std::unique_ptr<Tegra::CachedMacro> draws =
        macros.GetHLEProgram(MultiDrawIndexedIndirectCount);
    e.Write(MAXWELL3D_REG_INDEX(const_buffer.size), 0x1000);
    e.Write(MAXWELL3D_REG_INDEX(const_buffer.address_low),
            static_cast<uint32_t>(CopyFixture::Destination));
    e.maxwell3d.ConsumeSink();
    // Four draws, and the arguments of one
    e.maxwell3d.FrontHLEMacro(
        draws.get(), {0, 4, static_cast<uint32_t>(Topo::Quads), 0, 4, 8, 1, 0, 0, 0}, 0);
    const std::vector<Recorder::Call> calls = e.Run();
    Check(calls.size() == 1 && calls[0].args.count == 8, "draws past the macro parameters");

    const std::unique_ptr<Tegra::CachedMacro> select = macros.GetHLEProgram(SelectConstBuffer);
    e.Write(MAXWELL3D_REG_INDEX(shadow_scratch) + 43, 0x12345678);
    e.Write(MAXWELL3D_REG_INDEX(shadow_scratch) + 48, 0x100);
    e.maxwell3d.ConsumeSink();
    const auto selected = [&](uint32_t index) {
        e.maxwell3d.FrontHLEMacro(select.get(), {index}, 0);
        return std::array{
            e.maxwell3d.GetFrontRegisterValue(MAXWELL3D_REG_INDEX(const_buffer.size)),
            e.maxwell3d.GetFrontRegisterValue(MAXWELL3D_REG_INDEX(const_buffer.address_high)),
            e.maxwell3d.GetFrontRegisterValue(MAXWELL3D_REG_INDEX(const_buffer.address_low))};
    };
    Check(selected(1) == std::array<uint32_t, 3>{0x100, 0x12, 0x34567800}, "constant buffer choice");
    Check(selected(0x10000000) == std::array<uint32_t, 3>{},
          "a constant buffer choice past the scratch registers");
}
} // namespace

int main() {
    TestDraws();
    TestInstances();
    TestStateOrder();
    TestMemoryWrites();
    TestMultiDrawOffset();
    TestMacroBounds();
    if (failures != 0) {
        std::fprintf(stderr, "%u checks failed\n", failures);
        return 1;
    }
    std::puts("Maxwell3D command tests passed");
    return 0;
}
