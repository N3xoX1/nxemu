// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_frontend.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/texture_cache/samples_helper.h"

namespace VideoCommon::IR {
namespace {

using Tegra::Engines::Maxwell3D;
using Maxwell = Maxwell3D::Regs;
using Clock = std::chrono::steady_clock;

constexpr std::uint64_t REPORT_FRAMES = 600;
constexpr std::array<const char*, NumBlockKinds> KIND_NAMES{"targets", "viewports",
                                                            "vertex buffers", "programs"};
/// One draw, block entry or emit in 64 is timed: two clock reads each would weigh on the cost
constexpr std::uint64_t TIMED_MASK = 63;

/// Written by one thread, read by the report: a relaxed load and store, not a locked add
struct Counter {
    std::atomic<std::uint64_t> value{0};
    void Add(std::uint64_t amount = 1) {
        value.store(value.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
    }
    std::uint64_t Get() const {
        return value.load(std::memory_order_relaxed);
    }
};

struct Timer {
    Counter nanoseconds;
    Counter samples;
    double Average() const {
        return static_cast<double>(nanoseconds.Get()) /
               static_cast<double>(std::max<std::uint64_t>(samples.Get(), 1));
    }
};

/// Decode thread
struct DecodeStats {
    Counter emits; ///< entries queued
    Timer emit_time;
    std::array<Counter, NumBlockKinds> sent{};
    Counter unknown; ///< kinds sent as unknown
};

/// GPU thread
struct Stats {
    std::uint64_t frames = 0;
    Counter draws;
    Counter legacy_draws;
    Timer draw_time;
    Counter applies;
    Timer apply_time;
    std::array<Counter, NumBlockKinds> built{};      ///< built on the GPU thread
    std::array<Counter, NumBlockKinds> mismatches{}; ///< verify: decode block != registers
    std::array<Counter, NumBlockKinds> backend_mismatches{}; ///< verify: backend state differs
    std::uint64_t frame_commands = 0; ///< direct draws in the current frame, all channels
    std::uint64_t window_commands_max = 0;
};

DecodeStats& GetDecodeStats() {
    static DecodeStats stats;
    return stats;
}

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

void BuildTargets(const Maxwell& regs, TargetsBlock& block) {
    using Tegra::Texture::MsaaMode;
    const std::uint32_t count = regs.rt_control.count;
    block.color_count = count;
    for (std::uint32_t slot = 0; slot < count && slot < TargetsBlock::MaxColors; ++slot) {
        const Maxwell::RenderTargetConfig& rt = regs.rt[slot];
        if (rt.format == Tegra::RenderTargetFormat::NONE || rt.Address() == 0) {
            continue;
        }
        TargetsBlock::Surface& surface = block.colors[slot];
        surface.address = rt.Address();
        surface.format = VideoCore::Surface::PixelFormatFromRenderTargetFormat(rt.format);
        surface.layout = ToLayout(rt.tile_mode);
        if (rt.tile_mode.is_pitch_linear != 0) {
            // The width register holds the row pitch in bytes
            surface.pitch = rt.width;
            surface.width = rt.width / VideoCore::Surface::BytesPerBlock(surface.format);
        } else {
            surface.width = rt.width;
        }
        surface.height = rt.height;
        surface.layers = rt.depth;
        surface.base_layer = rt.base_layer;
        surface.layer_stride = rt.array_pitch << 2;
        surface.volume = static_cast<std::uint8_t>(rt.volume.Value());
        surface.three_d = rt.tile_mode.dim_control ==
                                  Maxwell::TileMode::DimensionControl::DefineDepthSize
                              ? 1
                              : 0;
    }
    for (std::uint32_t i = 0; i < TargetsBlock::MaxColors; ++i) {
        block.output_slots[i] = static_cast<std::uint8_t>(regs.rt_control.Map(i));
    }
    block.samples_mode = static_cast<std::uint32_t>(regs.anti_alias_samples_mode);
    block.depth_samples_mode = block.samples_mode;
    if (regs.zeta_enable != 0 && regs.zeta.Address() != 0) {
        TargetsBlock::Surface& depth = block.depth;
        depth.address = regs.zeta.Address();
        depth.format = VideoCore::Surface::PixelFormatFromDepthFormat(regs.zeta.format);
        depth.width = regs.zeta_size.width;
        depth.height = regs.zeta_size.height;
        depth.layout = ToLayout(regs.zeta.tile_mode);
        if (regs.zeta.tile_mode.is_pitch_linear != 0) {
            depth.pitch = depth.width * VideoCore::Surface::BytesPerBlock(depth.format);
        }
        depth.three_d = regs.zeta.tile_mode.is_pitch_linear == 0 &&
                                regs.zeta.tile_mode.dim_control ==
                                    Maxwell::TileMode::DimensionControl::DefineDepthSize
                            ? 1
                            : 0;
        depth.layers = depth.three_d != 0 ||
                               regs.zeta_size.dim_control !=
                                   Maxwell::ZetaSize::DimensionControl::ArraySizeIsOne
                           ? regs.zeta_size.depth.Value()
                           : 1;
        depth.layer_stride = regs.zeta.array_pitch << 2;
        // Target independent rasterization: single-sample color, depth at the raster rate
        if (regs.anti_alias_raster != Maxwell::AntiAliasRaster::Mode1x1 &&
            regs.anti_alias_samples_mode == MsaaMode::Msaa1x1) {
            const MsaaMode raster_mode = static_cast<MsaaMode>(regs.anti_alias_raster);
            bool use_raster = regs.tir_mode == Maxwell::TIRMode::RasterNTargetM;
            if (!use_raster) {
                // Clears can come before the mode is set: a depth target sized for the raster
                // samples stays multisampled
                const Maxwell::RenderTargetConfig& rt0 = regs.rt[0];
                use_raster = rt0.Address() != 0 &&
                             rt0.format != Tegra::RenderTargetFormat::NONE &&
                             regs.zeta_size.width == rt0.width * NumSamplesX(raster_mode) &&
                             regs.zeta_size.height == rt0.height * NumSamplesY(raster_mode);
            }
            if (use_raster) {
                block.depth_samples_mode = static_cast<std::uint32_t>(raster_mode);
            }
        }
    }
    block.clip_width = regs.surface_clip.width;
    block.clip_height = regs.surface_clip.height;
}

void BuildViewports(const Maxwell& regs, ViewportsBlock& block) {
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
    block.clip_x = regs.surface_clip.x;
    block.clip_y = regs.surface_clip.y;
    block.clip_width = regs.surface_clip.width;
    block.clip_height = regs.surface_clip.height;
}

void BuildVertexBuffers(const Maxwell& regs, VertexBuffersBlock& block) {
    for (std::size_t i = 0; i < VertexBuffersBlock::Count; ++i) {
        const Maxwell::VertexStream& stream = regs.vertex_streams[i];
        VertexBuffersBlock::Buffer& buffer = block.buffers[i];
        buffer.stride = stream.stride;
        if (!stream.IsEnabled()) {
            continue;
        }
        buffer.address = stream.Address();
        buffer.limit = regs.vertex_stream_limits[i].Address();
        buffer.divisor =
            regs.vertex_stream_instances.IsInstancingEnabled(i) ? std::max(stream.frequency, 1U) : 0;
    }
}

void BuildPrograms(const Maxwell& regs, ProgramsBlock& block) {
    const GpuAddress base = regs.program_region.Address();
    block.region = base;
    block.enabled_mask = 0;
    for (std::size_t i = 0; i < ProgramsBlock::Count; ++i) {
        if (!regs.IsShaderConfigEnabled(i)) {
            continue;
        }
        if (i == static_cast<std::size_t>(Maxwell::ShaderType::Pixel) &&
            regs.rasterize_enable == 0) {
            continue;
        }
        block.enabled_mask |= static_cast<std::uint8_t>(1U << i);
        block.programs[i] = base + regs.pipelines[i].offset;
    }
}

std::string Report(Stats& s) {
    const DecodeStats& d = GetDecodeStats();
    const double draws = static_cast<double>(std::max<std::uint64_t>(s.draws.Get(), 1));
    const double gpu_thread = s.draw_time.Average() +
                              s.apply_time.Average() * static_cast<double>(s.applies.Get()) / draws;
    const double decode =
        d.emit_time.Average() * static_cast<double>(d.emits.Get()) / draws;
    std::string out = fmt::format(
        "GPU IR, {} frames: {} direct draws, {} legacy draws, up to {} commands a frame\n"
        "  per draw: GPU thread {:.0f} ns (draw {:.0f} ns, block entries {:.0f} ns each on "
        "{:.1f} % of draws), decode thread {:.0f} ns\n",
        s.frames, s.draws.Get(), s.legacy_draws.Get(), s.window_commands_max, gpu_thread,
        s.draw_time.Average(), s.apply_time.Average(),
        100.0 * static_cast<double>(s.applies.Get()) / draws, decode);
    out += fmt::format("  kinds sent as unknown by decode: {}\n", d.unknown.Get());

    for (std::size_t i = 0; i < NumBlockKinds; ++i) {
        out += fmt::format("  {}: sent by decode on {:.1f} % of draws, built on the GPU thread "
                           "{} times, differing from the GPU thread registers {}, backend state "
                           "differing from the old path {}\n",
                           KIND_NAMES[i], 100.0 * static_cast<double>(d.sent[i].Get()) / draws,
                           s.built[i].Get(), s.mismatches[i].Get(),
                           s.backend_mismatches[i].Get());
    }
    return out;
}

const char* ReportPath() {
    static const char* const path = [] {
        const char* value = std::getenv("NXEMU_GPU_IR_REPORT");
        return value != nullptr && *value != 0 ? value : nullptr;
    }();
    return path;
}

void WriteReportFile(const std::string& text) {
    if (const char* path = ReportPath()) {
        if (std::FILE* file = std::fopen(path, "wb")) {
            std::fwrite(text.data(), 1, text.size(), file);
            std::fclose(file);
        }
    }
}

template <typename Block>
void AppendBlock(std::vector<std::uint32_t>& stream, const Block& block) {
    const std::size_t at = stream.size();
    stream.resize(at + sizeof(Block) / 4);
    std::memcpy(stream.data() + at, &block, sizeof(Block));
}

template <typename Block>
const std::uint32_t* ReadBlock(const std::uint32_t* words, Slot<Block>& slot) {
    std::memcpy(&slot.id, words, sizeof(BlockId));
    std::memcpy(&slot.block, words + 2, sizeof(Block));
    return words + 2 + sizeof(Block) / 4;
}

std::array<std::uint8_t, Maxwell::NUM_REGS> MakeRegisterKinds() {
    std::array<std::uint8_t, Maxwell::NUM_REGS> table{};
    const auto mark = [&table](std::size_t first, std::size_t bytes, std::uint8_t bits) {
        for (std::size_t i = first; i < first + (bytes + 3) / 4; ++i) {
            table[i] |= bits;
        }
    };
#define IR_FIELD(field)                                                                            \
    MAXWELL3D_REG_INDEX(field), sizeof(static_cast<const Maxwell*>(nullptr)->field)
    // Every register the Build functions read, so a write marks the block
    constexpr std::uint8_t targets = KindBit(BlockKind::Targets);
    mark(IR_FIELD(rt), targets);
    mark(IR_FIELD(rt_control), targets);
    mark(IR_FIELD(zeta), targets);
    mark(IR_FIELD(zeta_size), targets);
    mark(IR_FIELD(zeta_enable), targets);
    mark(IR_FIELD(anti_alias_samples_mode), targets);
    mark(IR_FIELD(anti_alias_raster), targets);
    mark(IR_FIELD(tir_mode), targets);
    mark(IR_FIELD(surface_clip), targets);
    constexpr std::uint8_t viewports = KindBit(BlockKind::Viewports);
    mark(IR_FIELD(viewport_transform), viewports);
    mark(IR_FIELD(viewports), viewports);
    mark(IR_FIELD(scissor_test), viewports);
    mark(IR_FIELD(window_origin), viewports);
    mark(IR_FIELD(depth_mode), viewports);
    mark(IR_FIELD(viewport_scale_offset_enabled), viewports);
    mark(IR_FIELD(surface_clip), viewports);
    constexpr std::uint8_t vertex_buffers = KindBit(BlockKind::VertexBuffers);
    mark(IR_FIELD(vertex_streams), vertex_buffers);
    mark(IR_FIELD(vertex_stream_limits), vertex_buffers);
    mark(IR_FIELD(vertex_stream_instances), vertex_buffers);
    constexpr std::uint8_t programs = KindBit(BlockKind::Programs);
    mark(IR_FIELD(program_region), programs);
    mark(IR_FIELD(pipelines), programs);
    mark(IR_FIELD(rasterize_enable), programs);
    // Methods DrawManager draws on, directly or through a deferred instanced draw
    for (const std::size_t method :
         {MAXWELL3D_REG_INDEX(draw.begin), MAXWELL3D_REG_INDEX(draw.end),
          MAXWELL3D_REG_INDEX(index_buffer32_first), MAXWELL3D_REG_INDEX(index_buffer16_first),
          MAXWELL3D_REG_INDEX(index_buffer8_first), MAXWELL3D_REG_INDEX(index_buffer32_subsequent),
          MAXWELL3D_REG_INDEX(index_buffer16_subsequent),
          MAXWELL3D_REG_INDEX(index_buffer8_subsequent),
          MAXWELL3D_REG_INDEX(vertex_array_instance_first),
          MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent)}) {
        table[method] |= DrawMethodBit;
    }
    // Methods that may flush a queued deferred instanced draw (ProcessQueryCondition / Clear)
    for (const std::size_t method :
         {MAXWELL3D_REG_INDEX(render_enable.address_high),
          MAXWELL3D_REG_INDEX(render_enable.address_low),
          MAXWELL3D_REG_INDEX(render_enable_override), MAXWELL3D_REG_INDEX(render_enable.mode),
          MAXWELL3D_REG_INDEX(clear_surface)}) {
        table[method] |= DeferredFlushBit;
    }
#undef IR_FIELD
    return table;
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

bool Stress() {
    static const bool stress = [] {
        const char* value = std::getenv("NXEMU_GPU_IR_STRESS");
        const bool on = value != nullptr && *value != 0 && std::strcmp(value, "0") != 0;
        if (on) {
            LOG_WARNING(HW_GPU, "GPU IR: stress test of the rare paths");
        }
        return on;
    }();
    return stress;
}

bool UseBlocks() {
    static const bool use = [] {
        const char* value = std::getenv("NXEMU_GPU_IR_USE");
        const bool result = GetMode() != Mode::Off && value != nullptr && *value != 0 &&
                            std::strcmp(value, "0") != 0;
        if (result) {
            LOG_INFO(HW_GPU, "GPU IR: the backend takes state from the blocks");
        }
        return result;
    }();
    return use;
}

void ReportBackendMismatch(BlockKind kind) {
    Counter& counter = GetStats().backend_mismatches[static_cast<std::size_t>(kind)];
    if (counter.Get() == 0) {
        LOG_WARNING(HW_GPU, "GPU IR: {} from the block differ from the old path",
                    KIND_NAMES[static_cast<std::size_t>(kind)]);
    }
    counter.Add();
}

const std::uint8_t* RegisterKinds() {
    static const std::array<std::uint8_t, Maxwell::NUM_REGS> table =
        GetMode() == Mode::Off ? std::array<std::uint8_t, Maxwell::NUM_REGS>{}
                               : MakeRegisterKinds();
    return table.data();
}

void OnFrame() {
    if (GetMode() == Mode::Off) {
        return;
    }
    Stats& s = GetStats();
    s.window_commands_max = std::max<std::uint64_t>(s.window_commands_max, s.frame_commands);
    s.frame_commands = 0;
    if (++s.frames % REPORT_FRAMES == 0) {
        const std::string text = Report(s);
        LOG_INFO(HW_GPU, "{}", text);
        WriteReportFile(text);
        s.window_commands_max = 0;
    } else if (s.frames % 30 == 0 && ReportPath() != nullptr) {
        // Short runs (GPU capture replays) still leave a report
        WriteReportFile(Report(s));
    }
}

template <BlockKind kind, typename Block, typename Build>
void DecodeFrontend::Send(Slot<Block>& slot, Build&& build, std::vector<std::uint32_t>& stream,
                          std::uint32_t& sent) {
    constexpr KindMask bit = KindBit(kind);
    Block block;
    std::memset(&block, 0, sizeof(block));
    build(block);
    if ((forced & bit) == 0 && slot.id != 0 &&
        std::memcmp(&block, &slot.block, sizeof(Block)) == 0) {
        return;
    }
    std::memcpy(&slot.block, &block, sizeof(Block));
    slot.id = id_source.Next();
    stream.push_back(static_cast<std::uint32_t>(slot.id));
    stream.push_back(static_cast<std::uint32_t>(slot.id >> 32));
    AppendBlock(stream, block);
    sent |= bit;
    GetDecodeStats().sent[static_cast<std::size_t>(kind)].Add();
}

bool DecodeFrontend::Emit(const Tegra::Engines::Maxwell3D& maxwell3d, KindMask build,
                          KindMask unknown, std::vector<std::uint32_t>& stream) {
    DecodeStats& d = GetDecodeStats();
    if (Stress() && ++stress_count % 3 == 0) [[unlikely]] {
        unknown |= build;
        build = 0;
    }
    const bool timed = (d.emits.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    const Maxwell& regs = maxwell3d.front_regs;
    const std::size_t at = stream.size();
    stream.push_back(0); // header
    stream.push_back(0); // kinds sent | unknown kinds << 8 | confirmed kinds << 16
    std::uint32_t sent = 0;
    if (build & KindBit(BlockKind::Targets)) {
        Send<BlockKind::Targets>(
            targets, [&regs](TargetsBlock& b) { BuildTargets(regs, b); }, stream, sent);
    }
    if (build & KindBit(BlockKind::Viewports)) {
        Send<BlockKind::Viewports>(
            viewports, [&regs](ViewportsBlock& b) { BuildViewports(regs, b); }, stream, sent);
    }
    if (build & KindBit(BlockKind::VertexBuffers)) {
        Send<BlockKind::VertexBuffers>(
            vertex_buffers, [&regs](VertexBuffersBlock& b) { BuildVertexBuffers(regs, b); },
            stream, sent);
    }
    if (build & KindBit(BlockKind::Programs)) {
        Send<BlockKind::Programs>(
            programs, [&regs](ProgramsBlock& b) { BuildPrograms(regs, b); }, stream, sent);
    }
    forced = static_cast<KindMask>((forced & ~sent) | unknown);
    // Built and unchanged: the GPU thread registers hold the block decode sent last
    const KindMask confirmed = static_cast<KindMask>(build & ~sent);
    if (sent == 0 && unknown == 0 && confirmed == 0) {
        stream.resize(at);
        return false;
    }
    stream[at + 1] = sent | (static_cast<std::uint32_t>(unknown) << 8) |
                     (static_cast<std::uint32_t>(confirmed) << 16);
    stream[at] = StreamKindBlocks | static_cast<std::uint32_t>((stream.size() - at - 1) << 8);
    d.unknown.Add(static_cast<std::uint64_t>(std::popcount(static_cast<unsigned>(unknown))));
    d.emits.Add();
    if (timed) {
        d.emit_time.samples.Add();
        d.emit_time.nanoseconds.Add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
    return true;
}

void DecodeFrontend::Reset() {
    targets.id = 0;
    viewports.id = 0;
    vertex_buffers.id = 0;
    programs.id = 0;
    forced = 0;
}

BlockIds::BlockIds() {
    static std::atomic<BlockId> instances{0};
    base = (BlockId{1} + (instances.fetch_add(1, std::memory_order_relaxed) % 0x7FFF)) << 48;
}

MaxwellFrontend::MaxwellFrontend(Tegra::Engines::Maxwell3D& maxwell3d_) : maxwell3d{maxwell3d_} {}

void MaxwellFrontend::Reset() {
    targets.id = 0;
    viewports.id = 0;
    vertex_buffers.id = 0;
    programs.id = 0;
    rebuild = AllKinds;
    draw_ready = false;
}

void MaxwellFrontend::Apply(const std::uint32_t* words, [[maybe_unused]] std::uint32_t count) {
    Stats& s = GetStats();
    const bool timed = (s.applies.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    const KindMask sent = static_cast<KindMask>(words[0] & 0xFF);
    const KindMask unknown = static_cast<KindMask>((words[0] >> 8) & 0xFF);
    const KindMask confirmed = static_cast<KindMask>(words[0] >> 16);
    const std::uint32_t* next = words + 1;
    if (sent & KindBit(BlockKind::Targets)) {
        next = ReadBlock(next, targets);
    }
    if (sent & KindBit(BlockKind::Viewports)) {
        next = ReadBlock(next, viewports);
    }
    if (sent & KindBit(BlockKind::VertexBuffers)) {
        next = ReadBlock(next, vertex_buffers);
    }
    if (sent & KindBit(BlockKind::Programs)) {
        next = ReadBlock(next, programs);
    }
    // A decode block holds what this side's registers hold here, HLE writes included: decode
    // marks the kinds an HLE macro changes, or sends them as unknown
    KindMask known = sent;
    // A confirmed kind is the decode block this side holds, unless this side built its own
    const auto confirm = [&](BlockKind kind, BlockId id) {
        if ((confirmed & KindBit(kind)) != 0 && id != 0 && (id & ExecuteBuiltId) == 0) {
            known |= KindBit(kind);
        }
    };
    confirm(BlockKind::Targets, targets.id);
    confirm(BlockKind::Viewports, viewports.id);
    confirm(BlockKind::VertexBuffers, vertex_buffers.id);
    confirm(BlockKind::Programs, programs.id);
    rebuild = static_cast<KindMask>((rebuild & ~known) | unknown);
    s.applies.Add();
    if (timed) {
        s.apply_time.samples.Add();
        s.apply_time.nanoseconds.Add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
}

template <BlockKind kind, typename Block, typename Build>
BlockId MaxwellFrontend::Current(Slot<Block>& slot, Build&& build) {
    constexpr KindMask bit = KindBit(kind);
    const bool must_build = (rebuild & bit) != 0;
    if (!must_build && GetMode() != Mode::Verify) {
        return slot.id;
    }
    Block block;
    std::memset(&block, 0, sizeof(block));
    build(block);
    Stats& s = GetStats();
    const bool same = slot.id != 0 && std::memcmp(&block, &slot.block, sizeof(Block)) == 0;
    if (must_build) {
        rebuild &= static_cast<KindMask>(~bit);
        s.built[static_cast<std::size_t>(kind)].Add();
    } else if (!same) {
        s.mismatches[static_cast<std::size_t>(kind)].Add();
    }
    if (!same) {
        std::memcpy(&slot.block, &block, sizeof(Block));
        slot.id = ExecuteBuiltId | id_source.Next();
    }
    return slot.id;
}

void MaxwellFrontend::OnDirectDraw(bool indexed, std::uint32_t instance_count) {
    Stats& s = GetStats();
    const bool timed = (s.draws.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    const Maxwell& regs = maxwell3d.regs;
    if (Stress() && ++stress_count % 5 == 0) [[unlikely]] {
        rebuild = AllKinds;
    }

    DrawCommand command;
    std::memset(&command, 0, sizeof(command));
    std::array<BlockId, NumBlockKinds>& ids = command.blocks;
    ids[static_cast<std::size_t>(BlockKind::Targets)] = Current<BlockKind::Targets>(
        targets, [&regs](TargetsBlock& b) { BuildTargets(regs, b); });
    ids[static_cast<std::size_t>(BlockKind::Viewports)] = Current<BlockKind::Viewports>(
        viewports, [&regs](ViewportsBlock& b) { BuildViewports(regs, b); });
    ids[static_cast<std::size_t>(BlockKind::VertexBuffers)] = Current<BlockKind::VertexBuffers>(
        vertex_buffers, [&regs](VertexBuffersBlock& b) { BuildVertexBuffers(regs, b); });
    ids[static_cast<std::size_t>(BlockKind::Programs)] = Current<BlockKind::Programs>(
        programs, [&regs](ProgramsBlock& b) { BuildPrograms(regs, b); });
    command.args = BuildArgs(indexed, instance_count);

    ++s.frame_commands;
    last_command = command;
    draw_ready = true;
    s.draws.Add();
    if (timed) {
        s.draw_time.samples.Add();
        s.draw_time.nanoseconds.Add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
}

void MaxwellFrontend::OnLegacyDraw() {
    draw_ready = false;
    GetStats().legacy_draws.Add();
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
