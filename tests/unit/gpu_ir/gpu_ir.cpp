// SPDX-License-Identifier: GPL-2.0-or-later
//
// GPU IR without a game: Maxwell registers lowered to blocks, against the formulas the register
// path of the rasterizer uses, then the block storage and the program handles.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "video_settings.h"
#include "yuzu_video_core/ir/block_arena.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/program_table.h"

VideoSettings videoSettings{}; // surface.cpp reads it

namespace {

using namespace VideoCommon::IR;
using Tegra::Engines::Maxwell3D;
using Regs = MaxwellRegs;

unsigned failures = 0;
void Check(bool ok, const char* label) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

std::unique_ptr<Regs> EmptyRegs() {
    std::unique_ptr<Regs> regs = std::make_unique<Regs>();
    std::memset(static_cast<void*>(regs.get()), 0, sizeof(Regs));
    regs->rt_control.count.Assign(0);
    return regs;
}

template <typename Block>
Block ZeroBlock() {
    Block block;
    std::memset(static_cast<void*>(&block), 0, sizeof(block));
    return block;
}

ViewportsBlock Viewports(const Regs& regs) {
    ViewportsBlock block = ZeroBlock<ViewportsBlock>();
    LowerViewports(regs, block);
    return block;
}

TargetsBlock Targets(const Regs& regs) {
    TargetsBlock block = ZeroBlock<TargetsBlock>();
    LowerTargets(regs, block);
    return block;
}

VertexBuffersBlock VertexBuffers(const Regs& regs) {
    VertexBuffersBlock block = ZeroBlock<VertexBuffersBlock>();
    LowerVertexBuffers(regs, block);
    return block;
}

ProgramsBlock Programs(const Regs& regs, ProgramTable& table) {
    ProgramNames names;
    ProgramsBlock block = ZeroBlock<ProgramsBlock>();
    LowerPrograms(regs, table, names, block);
    return block;
}

void TestViewportsMatchRegisters() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    std::mt19937 random{1234};
    std::uniform_int_distribution<int> value{-4096, 4096};
    std::uniform_int_distribution<std::uint32_t> edge{0, 4096};
    regs->viewport_scale_offset_enabled = 1;
    for (int round = 0; round < 2000; ++round) {
        const bool lower_left = round % 2 != 0;
        const bool minus_one = round % 3 == 0;
        regs->window_origin.mode.Assign(lower_left ? Regs::WindowOrigin::Mode::LowerLeft
                                                   : Regs::WindowOrigin::Mode::UpperLeft);
        regs->depth_mode = minus_one ? Regs::DepthMode::MinusOneToOne : Regs::DepthMode::ZeroToOne;
        regs->surface_clip.height.Assign(edge(random));
        const float clip_height = static_cast<float>(regs->surface_clip.height.Value());
        for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
            Regs::ViewportTransform& transform = regs->viewport_transform[i];
            transform.scale_x = static_cast<float>(value(random)) / 3.0f;
            transform.scale_y = static_cast<float>(value(random)) / 3.0f;
            transform.scale_z = static_cast<float>(value(random)) / 4096.0f;
            transform.translate_x = static_cast<float>(value(random)) / 7.0f;
            transform.translate_y = static_cast<float>(value(random)) / 7.0f;
            transform.translate_z = static_cast<float>(value(random)) / 4096.0f;
            Regs::ScissorTest& scissor = regs->scissor_test[i];
            scissor.enable = i % 4 != 3;
            scissor.min_x.Assign(edge(random));
            scissor.max_x.Assign(edge(random));
            scissor.min_y.Assign(edge(random));
            scissor.max_y.Assign(edge(random));
        }
        const ViewportsBlock block = Viewports(*regs);
        bool viewports_ok = block.whole_render_area == 0;
        bool scissors_ok = block.scissor_mask == 0x7777;
        for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
            const Regs::ViewportTransform& src = regs->viewport_transform[i];
            const ViewportsBlock::Viewport& viewport = block.viewports[i];
            float y = src.translate_y - src.scale_y;
            float height = src.scale_y * 2.0f;
            if (lower_left) {
                y = clip_height - y;
                height = -height;
            }
            viewports_ok &= viewport.x == src.translate_x - src.scale_x && viewport.y == y &&
                            viewport.width == src.scale_x * 2.0f && viewport.height == height &&
                            viewport.min_depth ==
                                src.translate_z - src.scale_z * (minus_one ? 1.0f : 0.0f) &&
                            viewport.max_depth == src.translate_z + src.scale_z;

            const Regs::ScissorTest& cut = regs->scissor_test[i];
            const ViewportsBlock::Scissor& scissor = block.scissors[i];
            if (cut.enable == 0) {
                scissors_ok &= scissor.min_x == 0 && scissor.min_y == 0 && scissor.max_x == 0 &&
                               scissor.max_y == 0;
                continue;
            }
            std::int32_t min_y = static_cast<std::int32_t>(cut.min_y.Value());
            std::int32_t max_y = static_cast<std::int32_t>(cut.max_y.Value());
            if (lower_left) {
                const std::int32_t surface = static_cast<std::int32_t>(regs->surface_clip.height);
                const std::int32_t top = surface - max_y;
                max_y = surface - min_y;
                min_y = top;
            }
            scissors_ok &= scissor.min_x == static_cast<std::int32_t>(cut.min_x.Value()) &&
                           scissor.max_x == static_cast<std::int32_t>(cut.max_x.Value()) &&
                           scissor.min_y == std::max(min_y, 0) && scissor.max_y == std::max(max_y, 0);
        }
        if (!viewports_ok || !scissors_ok) {
            Check(viewports_ok, "viewports are the register transforms");
            Check(scissors_ok, "scissors are the register scissors, flipped and clamped");
            return;
        }
    }
}

void TestWholeRenderArea() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->surface_clip.x.Assign(8);
    regs->surface_clip.y.Assign(12);
    regs->surface_clip.width.Assign(128);
    regs->surface_clip.height.Assign(192);
    for (const bool lower_left : {false, true}) {
        regs->window_origin.mode.Assign(lower_left ? Regs::WindowOrigin::Mode::LowerLeft
                                                   : Regs::WindowOrigin::Mode::UpperLeft);
        const ViewportsBlock block = Viewports(*regs);
        Check(block.whole_render_area == 1 && block.scissor_mask == 0xFFFF,
              "no transform: the whole area, and every scissor cuts");
        const ViewportsBlock::Viewport& viewport = block.viewports[15];
        Check(std::signbit(viewport.height) == lower_left, "the sign of the height is the origin");
        Check(viewport.x == 8.0f && viewport.width == 128.0f &&
                  std::min(viewport.y, viewport.y + viewport.height) == 12.0f &&
                  std::abs(viewport.height) == 192.0f && viewport.min_depth == 0.0f &&
                  viewport.max_depth == 1.0f,
              "the viewport is the surface clip");
        const ViewportsBlock::Scissor& scissor = block.scissors[15];
        Check(scissor.min_x == 8 && scissor.min_y == 12 && scissor.max_x == 136 &&
                  scissor.max_y == 204,
              "the scissor is the surface clip");
    }
    // An empty area must still say which way is up
    regs->surface_clip.height.Assign(0);
    Check(std::signbit(Viewports(*regs).viewports[0].height), "an empty area keeps its origin");
}

void TestTargets() {
    using Tegra::Texture::MsaaMode;
    using DimensionControl = Regs::TileMode::DimensionControl;
    using VideoCore::Surface::PixelFormat;
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->rt_control.count.Assign(3);
    regs->rt_control.target0.Assign(2);
    Regs::RenderTargetConfig& tiled = regs->rt[0];
    tiled.address_low = 0x10000;
    tiled.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    tiled.width = 1280;
    tiled.height = 720;
    tiled.depth.Assign(6);
    tiled.array_pitch = 0x1000;
    tiled.tile_mode.block_height.Assign(4);
    Regs::RenderTargetConfig& linear = regs->rt[1];
    linear = tiled;
    linear.address_high = 1;
    linear.width = 5120;
    linear.tile_mode.is_pitch_linear.Assign(1);
    Regs::RenderTargetConfig& volume = regs->rt[2];
    volume = tiled;
    volume.tile_mode.block_depth.Assign(2);
    volume.tile_mode.dim_control.Assign(DimensionControl::DefineDepthSize);
    regs->rt[3] = tiled; // Past the count: not a target
    regs->surface_clip.width.Assign(1280);
    regs->surface_clip.height.Assign(720);

    TargetsBlock block = Targets(*regs);
    const TargetsBlock::Surface& color = block.colors[0];
    Check(color.address == 0x10000 && color.format == PixelFormat::A8B8G8R8_UNORM &&
              color.width == 1280 && color.height == 720 && color.layers == 6 &&
              color.layer_stride == 0x4000 && color.pitch == 0,
          "tiled color target");
    Check(color.tiling == SurfaceTiling::Block && color.kind == SurfaceKind::Layered &&
              color.block_bytes_log2 == 6 && color.block_rows_log2 == 7 &&
              color.block_slices_log2 == 0,
          "a 16 GOB block is 64 bytes by 128 rows by 1 slice");
    Check(block.colors[1].address == 0x1'0001'0000 && block.colors[1].pitch == 5120 &&
              block.colors[1].width == 1280 && block.colors[1].tiling == SurfaceTiling::Linear &&
              block.colors[1].block_rows_log2 == 0,
          "a linear target has a pitch and no block");
    Check(block.colors[2].kind == SurfaceKind::Volume && block.colors[2].block_slices_log2 == 2,
          "volume target");
    Check(block.colors[3].address == 0, "no target past the count");
    Check(block.output_slots[0] == 2 && block.render_width == 1280 && block.render_height == 720 &&
              block.color_samples == 1 && block.depth_samples == 1 && block.depth.address == 0,
          "output slots, render area and samples");

    regs->rt[0].format = Tegra::RenderTargetFormat::NONE;
    Check(Targets(*regs).colors[0].address == 0, "a target without format is no target");
    regs->rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;

    // Depth, with every way its sample count is found
    regs->zeta_enable = 1;
    regs->zeta.address_low = 0x900000;
    regs->zeta.format = Tegra::DepthFormat::Z32_FLOAT;
    regs->zeta_size.width = 1280;
    regs->zeta_size.height = 720;
    regs->zeta_size.depth.Assign(5);
    regs->zeta_size.dim_control.Assign(Regs::ZetaSize::DimensionControl::ArraySizeIsOne);
    block = Targets(*regs);
    Check(block.depth.address == 0x900000 && block.depth.format == PixelFormat::D32_FLOAT &&
              block.depth.layers == 1,
          "depth target, one layer");
    regs->zeta_size.dim_control.Assign(Regs::ZetaSize::DimensionControl::DefineArraySize);
    Check(Targets(*regs).depth.layers == 5, "depth target, array");
    regs->anti_alias_raster = Regs::AntiAliasRaster::Mode4x2_D3D;
    Check(Targets(*regs).depth_samples == 1, "raster samples alone do not change the depth");
    regs->tir_mode = Regs::TIRMode::RasterNTargetM;
    block = Targets(*regs);
    Check(block.depth_samples == 8 && block.color_samples == 1, "target independent rasterization");
    regs->tir_mode = Regs::TIRMode::Disabled;
    regs->zeta_size.width = 1280 * 4;
    regs->zeta_size.height = 720 * 2;
    Check(Targets(*regs).depth_samples == 8, "a depth target sized for the raster samples");
    regs->anti_alias_samples_mode = MsaaMode::Msaa2x2;
    block = Targets(*regs);
    Check(block.color_samples == 4 && block.depth_samples == 4, "multisampled color and depth");
}

void TestVertexBuffers() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    Regs::VertexStream& stream = regs->vertex_streams[3];
    stream.stride.Assign(24);
    stream.address_high = 2;
    stream.address_low = 0x1000;
    regs->vertex_stream_limits[3].address_high = 2;
    regs->vertex_stream_limits[3].address_low = 0x1FFF;
    VertexBuffersBlock block = VertexBuffers(*regs);
    Check(block.buffers[3].address == 0 && block.buffers[3].size == 0 &&
              block.buffers[3].stride == 24,
          "a disabled stream only keeps its stride");
    stream.enable.Assign(1);
    block = VertexBuffers(*regs);
    Check(block.buffers[3].address == 0x2'0000'1000 && block.buffers[3].size == 0x1000,
          "the limit is the last byte");
}

void TestPrograms() {
    std::unique_ptr<Regs> regs = EmptyRegs();
    regs->program_region.address_low = 0x100000;
    regs->pipelines[1].offset = 0x30;
    regs->pipelines[5].enable.Assign(1);
    regs->pipelines[5].offset = 0x500;
    ProgramTable table;
    ProgramNames decode_names;
    ProgramNames gpu_names;
    ProgramsBlock block = ZeroBlock<ProgramsBlock>();
    LowerPrograms(*regs, table, decode_names, block);
    Check(block.programs[0] == 0 && block.programs[1] != 0 && block.programs[5] == 0,
          "VertexB is always on, the fragment stage is off without rasterization");
    Check(table.Source(block.programs[1]) == ProgramSource{0x100000, 0x100030}, "program source");
    regs->rasterize_enable = 1;
    ProgramsBlock other = ZeroBlock<ProgramsBlock>();
    LowerPrograms(*regs, table, gpu_names, other);
    Check(other.programs[1] == block.programs[1], "both sides give a program the same handle");
    Check(table.Source(other.programs[5]) == ProgramSource{0x100000, 0x100500}, "fragment program");
    // Another region with the same first byte is another program: branches have another base
    regs->program_region.address_low = 0x100010;
    regs->pipelines[1].offset = 0x20;
    other = ZeroBlock<ProgramsBlock>();
    LowerPrograms(*regs, table, gpu_names, other);
    Check(other.programs[1] != block.programs[1], "the code region is part of the name");
}

/// A write to a register outside the table must not change its block: the decode side would send
/// nothing and the draw would use an old block
void TestRegisterKinds() {
    const std::array<std::uint8_t, Regs::NUM_REGS> kinds = LoweredRegisterKinds();
    ProgramTable table;
    for (const bool transform : {false, true}) {
        // A state where every field matters: two targets, depth, streams and stages enabled
        std::unique_ptr<Regs> regs = EmptyRegs();
        regs->viewport_scale_offset_enabled = transform ? 1 : 0;
        regs->rt_control.count.Assign(8);
        for (std::size_t i = 0; i < 8; ++i) {
            regs->rt[i].address_low = 0x10000;
            regs->rt[i].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
            regs->scissor_test[i].enable = 1;
            regs->viewport_transform[i].scale_z = 1.0f;
        }
        regs->zeta_size.width = 64; // Not the size of the raster samples
        regs->zeta_enable = 1;
        regs->zeta.address_low = 0x900000;
        regs->zeta.format = Tegra::DepthFormat::Z32_FLOAT;
        regs->anti_alias_raster = Regs::AntiAliasRaster::Mode4x2_D3D;
        regs->rasterize_enable = 1;
        for (std::size_t i = 0; i < Regs::NumVertexArrays; ++i) {
            regs->vertex_streams[i].enable.Assign(1);
            regs->vertex_streams[i].address_low = 0x5000;
        }
        for (std::size_t i = 0; i < ProgramsBlock::Count; ++i) {
            regs->pipelines[i].enable.Assign(1);
        }
        // Lowers again after each write every block the register is not marked for
        const TargetsBlock targets = Targets(*regs);
        const ViewportsBlock viewports = Viewports(*regs);
        const VertexBuffersBlock vertex_buffers = VertexBuffers(*regs);
        const ProgramsBlock programs = Programs(*regs, table);
        const auto same = [](const auto& a, const auto& b) {
            return std::memcmp(&a, &b, sizeof(a)) == 0;
        };
        for (std::size_t reg = 0; reg < Regs::NUM_REGS; ++reg) {
            const std::uint32_t old = regs->reg_array[reg];
            const auto marked = [&kinds, reg](BlockKind kind) {
                return (kinds[reg] & KindBit(kind)) != 0;
            };
            bool ok = true;
            for (const std::uint32_t bits : {0x1U, 0x10U, 0x10000U}) {
                regs->reg_array[reg] = old ^ bits;
                ok &= marked(BlockKind::Targets) || same(targets, Targets(*regs));
                ok &= marked(BlockKind::Viewports) || same(viewports, Viewports(*regs));
                ok &= marked(BlockKind::VertexBuffers) ||
                      same(vertex_buffers, VertexBuffers(*regs));
                ok &= marked(BlockKind::Programs) || same(programs, Programs(*regs, table));
            }
            regs->reg_array[reg] = old;
            if (!ok) {
                std::fprintf(stderr, "register 0x%zx changes a block it is not marked for\n", reg);
                Check(false, "every register a block reads marks it");
            }
        }
    }
}

struct TestBlock {
    std::array<std::uint32_t, 250> words;
};

TestBlock Filled(std::uint32_t value) {
    TestBlock block;
    block.words.fill(value);
    return block;
}

void TestArena() {
    BlockArena arena;
    // Drawing at once: two chunks for ever
    for (std::uint32_t i = 0; i < 10000; ++i) {
        if (!arena.Fits<TestBlock>()) {
            arena.NextChunk();
        }
        const TestBlock source = Filled(i);
        const TestBlock* const placed = arena.Place<TestBlock>(&source);
        Check(placed->words[0] == i && placed->words[249] == i, "a block holds what was placed");
    }
    Check(arena.NumChunks() == 2, "without leases two chunks are enough");

    // A consumer thread reads blocks long after the owner moved on
    struct Work {
        const TestBlock* block;
        std::uint32_t value;
        BlockArena::Lease lease;
    };
    constexpr std::size_t Draws = 20000;
    std::vector<Work> queue(Draws);
    std::atomic<std::size_t> ready{0};
    std::atomic<std::size_t> done{0};
    std::atomic<std::uint32_t> wrong{0};
    std::thread consumer([&] {
        for (std::size_t i = 0; i < Draws; ++i) {
            while (ready.load(std::memory_order_acquire) <= i) {
                std::this_thread::yield();
            }
            for (const std::uint32_t word : queue[i].block->words) {
                wrong += word != queue[i].value ? 1 : 0;
            }
            queue[i].lease.reset();
            done.store(i + 1, std::memory_order_release);
        }
    });
    for (std::size_t i = 0; i < Draws; ++i) {
        while (i - done.load(std::memory_order_acquire) > 1000) {
            std::this_thread::yield();
        }
        if (!arena.Fits<TestBlock>()) {
            arena.NextChunk();
        }
        const std::uint32_t value = static_cast<std::uint32_t>(i * 2654435761U);
        const TestBlock source = Filled(value);
        queue[i] = {arena.Place<TestBlock>(&source), value, arena.CurrentLease()};
        ready.store(i + 1, std::memory_order_release);
    }
    consumer.join();
    Check(wrong == 0, "a leased block never changes");
    // 1000 waiting blocks of 1000 bytes are 16 chunks
    Check(arena.NumChunks() <= 24, "chunks are reused once their leases are gone");
}

void TestProgramTable() {
    ProgramTable table;
    constexpr std::uint32_t Programs = 5000;
    const auto source_of = [](std::uint32_t i) {
        return ProgramSource{0x1000ULL * (i % 3), 0x100ULL * i};
    };
    // Two sides name the same programs at the same time, in another order
    std::array<std::vector<ProgramHandle>, 2> handles;
    const auto name_all = [&](std::size_t side) {
        handles[side].resize(Programs);
        for (std::uint32_t n = 0; n < Programs; ++n) {
            const std::uint32_t i = side == 0 ? n : Programs - 1 - n;
            handles[side][i] = table.Handle(source_of(i));
            if (table.Source(handles[side][i]) != source_of(i)) {
                handles[side][i] = 0;
            }
        }
    };
    std::thread other([&] { name_all(1); });
    name_all(0);
    other.join();
    Check(handles[0] == handles[1], "a program has one handle");
    std::vector<ProgramHandle> sorted = handles[0];
    std::sort(sorted.begin(), sorted.end());
    Check(sorted.front() == 1 && sorted.back() == Programs &&
              std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end(),
          "handles are the numbers from 1 up");
}

} // namespace

int main() {
    TestViewportsMatchRegisters();
    TestWholeRenderArea();
    TestTargets();
    TestVertexBuffers();
    TestPrograms();
    TestRegisterKinds();
    TestArena();
    TestProgramTable();
    if (failures != 0) {
        std::fprintf(stderr, "%u checks failed\n", failures);
        return 1;
    }
    std::puts("GPU IR tests passed");
    return 0;
}
