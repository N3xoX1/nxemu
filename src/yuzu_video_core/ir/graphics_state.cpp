// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/graphics_state.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <tuple>
#include <utility>

#include "module_common/log.h"
#include "yuzu_video_core/coherence/physical_dependencies.h"
#include "yuzu_video_core/ir/block_delta.h"
#include "yuzu_video_core/ir/block_sender.h"
#include "yuzu_video_core/ir/ir_stats.h"

namespace VideoCommon::IR {
namespace {

constexpr std::uint64_t REPORT_FRAMES = 600;
constexpr std::array<const char*, NumBlockKinds> KIND_NAMES{
    "targets",       "viewports", "vertex buffers", "programs",        "raster",
    "depth stencil", "blend",     "vertex input",   "resource tables", "transform feedback"};

/// Calls func.operator()<Block>(kind) for each kind of block
template <typename Func>
void ForEachKind(Func&& func) {
    [&func]<std::size_t... Kinds>(std::index_sequence<Kinds...>) {
        (func.template operator()<std::tuple_element_t<Kinds, BlockTypes>>(Kinds), ...);
    }(std::make_index_sequence<NumBlockKinds>{});
}

/// Where a draw has the block of each kind
constexpr std::tuple DRAW_BLOCKS{&DrawBlocks::targets,         &DrawBlocks::viewports,
                                 &DrawBlocks::vertex_buffers,  &DrawBlocks::programs,
                                 &DrawBlocks::raster,          &DrawBlocks::depth_stencil,
                                 &DrawBlocks::blend,           &DrawBlocks::vertex_input,
                                 &DrawBlocks::resource_tables, &DrawBlocks::transform_feedback};

/// GPU thread
struct Stats {
    std::uint64_t frames = 0;
    Counter draws;
    Counter applies;
    Timer apply_time;
    std::array<Counter, NumBlockKinds> mismatches{};         ///< verify: decode block != registers
    std::array<Counter, NumBlockKinds> backend_mismatches{}; ///< verify: backend state differs
    std::array<Counter, NumBlockKinds> missed_changes{}; ///< verify: differences not in the changes
    std::uint64_t frame_commands = 0; ///< draws in the current frame, all channels
    std::uint64_t window_commands_max = 0;
};

alignas(64) constinit Stats STATS;

std::string Report(Stats& s) {
    const DecodeStats& d = DECODE_STATS;
    const double draws = static_cast<double>(std::max<std::uint64_t>(s.draws.Get(), 1));
    const double decode = d.emit_time.Average() * static_cast<double>(d.emits.Get()) / draws;
    std::string out = fmt::format(
        "GPU IR, {} frames: {} draws, up to {} a frame\n"
        "  block entries: {:.0f} ns each on the GPU thread, on {:.1f} % of draws; decode thread "
        "{:.0f} ns per draw\n",
        s.frames, s.draws.Get(), s.window_commands_max, s.apply_time.Average(),
        100.0 * static_cast<double>(s.applies.Get()) / draws, decode);

    for (std::size_t i = 0; i < NumBlockKinds; ++i) {
        out += fmt::format("  {}: sent by decode on {:.1f} % of draws, differing from the GPU "
                           "thread registers {}, backend state differing from them {}, changes "
                           "missed {}\n",
                           KIND_NAMES[i], 100.0 * static_cast<double>(d.sent[i].Get()) / draws,
                           s.mismatches[i].Get(), s.backend_mismatches[i].Get(),
                           s.missed_changes[i].Get());
    }
    out += Coherence::ActiveDependencyReport();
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

} // namespace

alignas(64) constinit DecodeStats DECODE_STATS;

namespace Options {
namespace {
Mode ReadMode() {
    const char* const value = std::getenv("NXEMU_GPU_IR");
    return value != nullptr && std::strcmp(value, "verify") == 0 ? Mode::Verify : Mode::On;
}
} // namespace

const Mode MODE = ReadMode();
} // namespace Options

void ReportBackendMismatch(BlockKind kind) {
    Counter& counter = STATS.backend_mismatches[static_cast<std::size_t>(kind)];
    if (counter.Get() == 0) {
        LOG_WARNING(HW_GPU, "GPU IR: {} from the block differ from the registers",
                    KIND_NAMES[static_cast<std::size_t>(kind)]);
    }
    counter.Add();
}

const bool COLLECT_STATS = Options::MODE == Mode::Verify || ReportPath() != nullptr;

void CountSentBlock(BlockKind kind) {
    DECODE_STATS.sent[static_cast<std::size_t>(kind)].Add();
}

void CountBlockMismatch(BlockKind kind) {
    Counter& counter = STATS.mismatches[static_cast<std::size_t>(kind)];
    if (counter.Get() == 0) {
        LOG_WARNING(HW_GPU, "GPU IR: the {} block differs from the registers",
                    KIND_NAMES[static_cast<std::size_t>(kind)]);
    }
    counter.Add();
}

void CountMissedChanges(BlockKind kind) {
    STATS.missed_changes[static_cast<std::size_t>(kind)].Add();
}

void OnFrame() {
    if (!COLLECT_STATS) [[likely]] {
        return;
    }
    Stats& s = STATS;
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

BlockIds::BlockIds() {
    static std::atomic<BlockId> instances{0};
    base = (BlockId{1} + (instances.fetch_add(1, std::memory_order_relaxed) % 0x7FFF)) << 48;
}

void DrawParameterTable::emplace(std::uint64_t key, DrawParameter value) {
    if (find(key) != end()) {
        return;
    }
    // With debug asserts off, a full table drops the entry rather than writing past it.
    ASSERT_OR_EXECUTE(count < entries.size(), { return; });
    entries[count++] = value_type{key, value};
}

GraphicsState::GraphicsState() {
    LOG_INFO(HW_GPU, "GPU IR: on{}", GetMode() == Mode::Verify ? ", verified" : "");
    dirty.SetAll();
    draw_blocks.program_table = &program_table;
    // Their id 0 tells there is none yet
    ForEachKind([this]<typename Block>(std::size_t) {
        draw_blocks.*std::get<const Block * DrawBlocks::*>(DRAW_BLOCKS) = &std::get<Block>(blocks);
    });
}

GraphicsState::~GraphicsState() = default;

void GraphicsState::Reset() {
    draw_blocks.command.blocks = {};
    index_range_known = false;
    if (checker) {
        checker->Reset();
    }
}

void GraphicsState::InvalidateBindingSignals() {
    undeclared_effects.Raise();
    std::array<std::uint32_t, MaxShaderStages> bound{};
    for (std::size_t stage = 0; stage < bound.size(); ++stage) {
        for (std::uint32_t slot = 0; slot < MaxConstantBuffers; ++slot) {
            bound[stage] |= constant_buffers[stage][slot].enabled ? 1U << slot : 0U;
        }
    }
    uniform_signals.RebindAll(bound);
    uniform_signals.PushUntrackedWrite();
}

const std::uint32_t* GraphicsState::ApplyKind(std::size_t kind, const std::uint32_t* next) {
    switch (static_cast<BlockKind>(kind)) {
    case BlockKind::Targets:
        return ReadBlock(std::get<TargetsBlock>(blocks), next);
    case BlockKind::Viewports:
        return ReadBlock(std::get<ViewportsBlock>(blocks), next);
    case BlockKind::VertexBuffers:
        return ReadBlock(std::get<VertexBuffersBlock>(blocks), next);
    case BlockKind::Programs:
        return ReadBlock(std::get<ProgramsBlock>(blocks), next);
    case BlockKind::Raster:
        return ReadBlock(std::get<RasterBlock>(blocks), next);
    case BlockKind::DepthStencil:
        return ReadBlock(std::get<DepthStencilBlock>(blocks), next);
    case BlockKind::Blend:
        return ReadBlock(std::get<BlendBlock>(blocks), next);
    case BlockKind::VertexInput:
        return ReadBlock(std::get<VertexInputBlock>(blocks), next);
    case BlockKind::ResourceTables:
        return ReadBlock(std::get<ResourceTablesBlock>(blocks), next);
    case BlockKind::TransformFeedback:
        return ReadBlock(std::get<TransformFeedbackBlock>(blocks), next);
    case BlockKind::Count:
        break;
    }
    return next;
}

void GraphicsState::Apply(const std::uint32_t* words, std::uint32_t count) {
    Stats& s = STATS;
    const ScopedTimer timer{s.apply_time, COLLECT_STATS ? s.applies.Get() : 1ULL};
    StateChanges sent_changes;
    std::memcpy(&sent_changes, words + 1, sizeof(sent_changes));
    changes.Add(sent_changes);
    // The words here start after the header of the stream entry
    const std::uint32_t* next = words + BlockHeaderWords;
    for (KindMask pending = static_cast<KindMask>(words[0]); pending != 0;
         pending &= static_cast<KindMask>(pending - 1)) {
        const std::size_t kind = static_cast<std::size_t>(std::countr_zero(pending));
        next = ApplyKind(kind, next);
        draw_blocks.command.blocks[kind] = id_source.Next();
    }
    ASSERT(static_cast<std::uint32_t>(next - words) == count);
    if (COLLECT_STATS) [[unlikely]] {
        s.applies.Add();
    }
}

void GraphicsState::Update() {
    if (checker) [[unlikely]] {
        checker->Check(blocks, changes);
    }
}

void GraphicsState::OnDraw(const DrawArgs& args, std::span<const std::uint8_t> inline_indices) {
    Update();
    if (COLLECT_STATS) [[unlikely]] {
        Stats& s = STATS;
        ++s.frame_commands;
        s.draws.Add();
    }
    DrawArgs& last = draw_blocks.command.args;
    if (args.indexed != 0) {
        const bool same = index_range_known && last.index_address == args.index_address &&
                          last.index_limit == args.index_limit &&
                          last.index_format == args.index_format && last.first == args.first &&
                          last.count == args.count;
        changes.AddIf(!same, StateGroup::IndexBuffer);
        // Inline indices are other data on each draw
        index_range_known = inline_indices.empty();
    } else {
        index_range_known = false;
    }
    last = args;
    draw_blocks.command.inline_indices = inline_indices;
}

void GraphicsState::OnIndirectDraw(const DrawArgs& args, const IndirectArgs& indirect) {
    OnDraw(args);
    draw_blocks.command.indirect = indirect;
}

} // namespace VideoCommon::IR
