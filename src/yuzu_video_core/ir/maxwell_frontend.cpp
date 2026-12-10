// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_frontend.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>

#include "yuzu_common/cityhash.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"

namespace VideoCommon::IR {
namespace {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

constexpr std::uint64_t REPORT_FRAMES = 600;
constexpr std::array<const char*, NumBlockKinds> KIND_NAMES{"targets", "viewports",
                                                            "vertex buffers", "programs",
                                                            "uniforms"};

struct KindStats {
    std::uint64_t changes = 0;         ///< new ids
    std::uint64_t missed = 0;          ///< verify: content changed with unchanged generations
    std::unordered_set<std::uint64_t> distinct; ///< distinct contents in the report window
};

struct Stats {
    std::uint64_t frames = 0;
    std::uint64_t draws = 0;
    std::uint64_t legacy_draws = 0;
    std::uint64_t reused = 0; ///< draws whose generations had not moved
    std::uint64_t nanoseconds = 0; ///< over the timed draws
    std::uint64_t timed_draws = 0;
    std::uint64_t window_draws = 0;
    std::uint64_t window_commands_max = 0;
    std::array<KindStats, NumBlockKinds> kinds{};
    std::vector<DrawCommand> stream; ///< the frame's commands, all channels
};

// The draw path runs on the GPU thread only
Stats& GetStats() {
    static Stats stats;
    return stats;
}

Topology ToTopology(Maxwell::PrimitiveTopology topology) {
    // The IR enum follows the hardware order, checked here so a reorder breaks the build
    static_assert(static_cast<int>(Topology::Patches) ==
                  static_cast<int>(Maxwell::PrimitiveTopology::Patches));
    return static_cast<Topology>(static_cast<std::uint32_t>(topology));
}

IndexFormat ToIndexFormat(Maxwell::IndexFormat format) {
    switch (format) {
    case Maxwell::IndexFormat::UnsignedByte:
        return IndexFormat::U8;
    case Maxwell::IndexFormat::UnsignedShort:
        return IndexFormat::U16;
    case Maxwell::IndexFormat::UnsignedInt:
    default:
        return IndexFormat::U32;
    }
}

ViewportSwizzle ToSwizzle(Maxwell::ViewportSwizzle swizzle) {
    return static_cast<ViewportSwizzle>(static_cast<std::uint32_t>(swizzle) & 7);
}

SurfaceLayout ToLayout(const Maxwell::TileMode& mode) {
    return SurfaceLayout{
        .pitch_linear = static_cast<std::uint8_t>(mode.is_pitch_linear.Value()),
        .block_width = static_cast<std::uint8_t>(mode.block_width.Value()),
        .block_height = static_cast<std::uint8_t>(mode.block_height.Value()),
        .block_depth = static_cast<std::uint8_t>(mode.block_depth.Value()),
    };
}

std::string Report(Stats& s) {
    const double draws = static_cast<double>(std::max<std::uint64_t>(s.draws, 1));
    std::string out = fmt::format(
        "GPU IR, {} frames: {} direct draws, {} legacy draws, {:.1f} % with no generation change, "
        "{:.0f} ns per draw, up to {} commands a frame\n",
        s.frames, s.draws, s.legacy_draws, 100.0 * static_cast<double>(s.reused) / draws,
        static_cast<double>(s.nanoseconds) /
            static_cast<double>(std::max<std::uint64_t>(s.timed_draws, 1)),
        s.window_commands_max);
    for (std::size_t i = 0; i < NumBlockKinds; ++i) {
        const KindStats& k = s.kinds[i];
        out += fmt::format("  {}: changes {:.1f} % of draws, {} distinct in the last {} draws, "
                           "missed by generations {}\n",
                           KIND_NAMES[i], 100.0 * static_cast<double>(k.changes) / draws,
                           k.distinct.size(), s.window_draws, k.missed);
    }
    return out;
}

void WriteReportFile(const std::string& text) {
    if (const char* path = std::getenv("NXEMU_GPU_IR_REPORT"); path != nullptr && *path != 0) {
        if (std::FILE* file = std::fopen(path, "wb")) {
            std::fwrite(text.data(), 1, text.size(), file);
            std::fclose(file);
        }
    }
}

void Publish(Stats& s) {
    const std::string text = Report(s);
    LOG_INFO(HW_GPU, "{}", text);
    WriteReportFile(text);
    for (KindStats& k : s.kinds) {
        k.distinct.clear();
    }
    s.window_draws = 0;
    s.window_commands_max = 0;
}

} // namespace

Mode GetMode() {
    static const Mode mode = [] {
        const char* value = std::getenv("NXEMU_GPU_IR");
        if (value == nullptr || *value == 0 || std::strcmp(value, "0") == 0) {
            return Mode::Off;
        }
        const Mode result = std::strcmp(value, "verify") == 0 ? Mode::Verify : Mode::Build;
        LOG_INFO(HW_GPU, "GPU IR: {}", result == Mode::Verify ? "build and verify" : "build");
        return result;
    }();
    return mode;
}

void OnFrame() {
    if (GetMode() == Mode::Off) {
        return;
    }
    Stats& s = GetStats();
    s.window_commands_max = std::max<std::uint64_t>(s.window_commands_max, s.stream.size());
    s.stream.clear();
    if (++s.frames % REPORT_FRAMES == 0) {
        Publish(s);
    } else if (s.frames % 30 == 0) {
        // Short runs (GPU capture replays) still leave a report
        WriteReportFile(Report(s));
    }
}

MaxwellFrontend::MaxwellFrontend(Tegra::Engines::Maxwell3D& maxwell3d_) : maxwell3d{maxwell3d_} {}

template <BlockKind kind, typename Block, typename Build>
BlockId MaxwellFrontend::Update(Slot<Block>& slot, bool unchanged, Build&& build) {
    static_assert(IsBlock<Block>);
    static BlockId next_id = 0;
    const bool verify = GetMode() == Mode::Verify;
    if (unchanged && slot.id != 0 && !verify) {
        return slot.id;
    }
    Block block;
    std::memset(&block, 0, sizeof(block));
    build(block);
    KindStats& stats = GetStats().kinds[static_cast<std::size_t>(kind)];
    if (slot.id != 0 && std::memcmp(&block, &slot.block, sizeof(Block)) == 0) {
        return slot.id;
    }
    if (unchanged && slot.id != 0) {
        ++stats.missed;
    }
    std::memcpy(&slot.block, &block, sizeof(Block));
    slot.id = ++next_id;
    ++stats.changes;
    if (verify) {
        // Statistics only: hashing every new block costs more than building it
        stats.distinct.insert(
            Common::CityHash64(reinterpret_cast<const char*>(&block), sizeof(Block)));
    }
    return slot.id;
}

void MaxwellFrontend::OnDirectDraw(bool indexed, std::uint32_t instance_count) {
    // Two clock reads per draw would weigh on what they measure: time one draw in 64
    const bool timed = (GetStats().draws & 63) == 0;
    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const std::uint64_t state = maxwell3d.DrawStateGeneration();
    const std::uint64_t buffers = maxwell3d.BufferGeneration();
    const bool state_same = state == state_generation;
    const bool buffers_same = buffers == buffer_generation;
    state_generation = state;
    buffer_generation = buffers;

    DrawCommand command;
    std::memset(&command, 0, sizeof(command));
    auto& ids = command.blocks;
    ids[static_cast<std::size_t>(BlockKind::Targets)] = Update<BlockKind::Targets>(
        targets, state_same, [this](TargetsBlock& b) { BuildTargets(b); });
    ids[static_cast<std::size_t>(BlockKind::Viewports)] = Update<BlockKind::Viewports>(
        viewports, state_same, [this](ViewportsBlock& b) { BuildViewports(b); });
    ids[static_cast<std::size_t>(BlockKind::VertexBuffers)] = Update<BlockKind::VertexBuffers>(
        vertex_buffers, state_same && buffers_same,
        [this](VertexBuffersBlock& b) { BuildVertexBuffers(b); });
    ids[static_cast<std::size_t>(BlockKind::Programs)] = Update<BlockKind::Programs>(
        programs, state_same, [this](ProgramsBlock& b) { BuildPrograms(b); });
    ids[static_cast<std::size_t>(BlockKind::Uniforms)] = Update<BlockKind::Uniforms>(
        uniforms, state_same && buffers_same, [this](UniformsBlock& b) { BuildUniforms(b); });
    command.args = BuildArgs(indexed, instance_count);

    Stats& s = GetStats();
    s.stream.push_back(command);
    ++s.draws;
    ++s.window_draws;
    s.reused += state_same && buffers_same ? 1 : 0;
    if (timed) {
        ++s.timed_draws;
        s.nanoseconds += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
    }
}

void MaxwellFrontend::OnLegacyDraw() {
    ++GetStats().legacy_draws;
}

void MaxwellFrontend::BuildTargets(TargetsBlock& block) const {
    const Maxwell& regs = maxwell3d.regs;
    const std::uint32_t count = regs.rt_control.count;
    block.color_count = count;
    for (std::uint32_t i = 0; i < count && i < TargetsBlock::MaxColors; ++i) {
        const Maxwell::RenderTargetConfig& rt = regs.rt[regs.rt_control.Map(i)];
        if (rt.format == Tegra::RenderTargetFormat::NONE || rt.Address() == 0) {
            continue;
        }
        TargetsBlock::Surface& surface = block.colors[i];
        surface.address = rt.Address();
        surface.format = VideoCore::Surface::PixelFormatFromRenderTargetFormat(rt.format);
        surface.width = rt.width;
        surface.height = rt.height;
        surface.layers = rt.depth;
        surface.base_layer = rt.base_layer;
        surface.layer_stride = rt.array_pitch << 2;
        surface.layout = ToLayout(rt.tile_mode);
        surface.volume = static_cast<std::uint8_t>(rt.volume.Value());
    }
    if (regs.zeta_enable != 0) {
        TargetsBlock::Surface& depth = block.depth;
        depth.address = regs.zeta.Address();
        depth.format = VideoCore::Surface::PixelFormatFromDepthFormat(regs.zeta.format);
        depth.width = regs.zeta_size.width;
        depth.height = regs.zeta_size.height;
        depth.layers = regs.zeta_size.dim_control ==
                               Maxwell::ZetaSize::DimensionControl::ArraySizeIsOne
                           ? 1
                           : regs.zeta_size.depth.Value();
        depth.layer_stride = regs.zeta.array_pitch << 2;
        depth.layout = ToLayout(regs.zeta.tile_mode);
    }
    block.samples_mode = static_cast<std::uint32_t>(regs.anti_alias_samples_mode);
    block.clip_width = regs.surface_clip.width;
    block.clip_height = regs.surface_clip.height;
}

void MaxwellFrontend::BuildViewports(ViewportsBlock& block) const {
    const Maxwell& regs = maxwell3d.regs;
    for (std::size_t i = 0; i < ViewportsBlock::Count; ++i) {
        const Maxwell::ViewportTransform& transform = regs.viewport_transform[i];
        ViewportsBlock::Viewport& viewport = block.viewports[i];
        viewport.scale[0] = transform.scale_x;
        viewport.scale[1] = transform.scale_y;
        viewport.scale[2] = transform.scale_z;
        viewport.translate[0] = transform.translate_x;
        viewport.translate[1] = transform.translate_y;
        viewport.translate[2] = transform.translate_z;
        viewport.depth_near = regs.viewports[i].depth_range_near;
        viewport.depth_far = regs.viewports[i].depth_range_far;
        viewport.swizzle = {ToSwizzle(transform.swizzle.x), ToSwizzle(transform.swizzle.y),
                            ToSwizzle(transform.swizzle.z), ToSwizzle(transform.swizzle.w)};

        const Maxwell::ScissorTest& src = regs.scissor_test[i];
        ViewportsBlock::Scissor& scissor = block.scissors[i];
        scissor.enable = src.enable != 0 ? 1 : 0;
        scissor.min_x = static_cast<std::uint16_t>(src.min_x.Value());
        scissor.max_x = static_cast<std::uint16_t>(src.max_x.Value());
        scissor.min_y = static_cast<std::uint16_t>(src.min_y.Value());
        scissor.max_y = static_cast<std::uint16_t>(src.max_y.Value());
    }
    block.origin_lower_left =
        regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft ? 1 : 0;
    block.depth_minus_one_to_one = regs.depth_mode == Maxwell::DepthMode::MinusOneToOne ? 1 : 0;
    block.transform_enabled = regs.viewport_scale_offset_enabled != 0 ? 1 : 0;
}

void MaxwellFrontend::BuildVertexBuffers(VertexBuffersBlock& block) const {
    const Maxwell& regs = maxwell3d.regs;
    for (std::size_t i = 0; i < VertexBuffersBlock::Count; ++i) {
        const Maxwell::VertexStream& stream = regs.vertex_streams[i];
        if (!stream.IsEnabled()) {
            continue;
        }
        VertexBuffersBlock::Buffer& buffer = block.buffers[i];
        buffer.address = stream.Address();
        buffer.limit = regs.vertex_stream_limits[i].Address();
        buffer.stride = stream.stride;
        buffer.divisor =
            regs.vertex_stream_instances.IsInstancingEnabled(i) ? std::max(stream.frequency, 1U) : 0;
    }
}

void MaxwellFrontend::BuildPrograms(ProgramsBlock& block) const {
    const Maxwell& regs = maxwell3d.regs;
    const GpuAddress base = regs.program_region.Address();
    for (std::size_t i = 0; i < ProgramsBlock::Count; ++i) {
        if (regs.IsShaderConfigEnabled(i)) {
            block.programs[i] = base + regs.pipelines[i].offset;
        }
    }
}

void MaxwellFrontend::BuildUniforms(UniformsBlock& block) const {
    for (std::size_t stage = 0; stage < UniformsBlock::Stages; ++stage) {
        const auto& buffers = maxwell3d.state.shader_stages[stage].const_buffers;
        for (std::size_t i = 0; i < UniformsBlock::Buffers; ++i) {
            if (buffers[i].enabled) {
                block.stages[stage][i].address = buffers[i].address;
                block.stages[stage][i].size = buffers[i].size;
            }
        }
    }
}

DrawArgs MaxwellFrontend::BuildArgs(bool indexed, std::uint32_t instance_count) const {
    const Tegra::Engines::DrawManager::State& draw = maxwell3d.draw_manager->GetDrawState();
    DrawArgs args;
    std::memset(&args, 0, sizeof(args));
    args.topology = ToTopology(draw.topology);
    args.indexed = indexed ? 1 : 0;
    args.base_instance = draw.base_instance;
    args.instance_count = instance_count;
    if (indexed) {
        args.index_address = draw.index_buffer.StartAddress();
        args.index_limit = draw.index_buffer.EndAddress();
        args.index_format = ToIndexFormat(draw.index_buffer.format);
        args.first = draw.index_buffer.first;
        args.count = draw.index_buffer.count;
        args.base_vertex = static_cast<std::int32_t>(draw.base_index);
    } else {
        args.first = draw.vertex_buffer.first;
        args.count = draw.vertex_buffer.count;
    }
    return args;
}

} // namespace VideoCommon::IR
