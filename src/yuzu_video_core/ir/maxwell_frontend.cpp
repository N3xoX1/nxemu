// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_frontend.h"
#include "yuzu_video_core/coherence/physical_dependencies.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/engines/word_stream.h"
#include "yuzu_video_core/engines/maxwell_3d.h"

namespace VideoCommon::IR {
namespace {

using Tegra::Engines::Maxwell3D;
using Maxwell = Maxwell3D::Regs;
using Clock = std::chrono::steady_clock;

constexpr std::uint64_t REPORT_FRAMES = 600;
constexpr std::array<const char*, NumBlockKinds> KIND_NAMES{
    "targets",       "viewports", "vertex buffers", "programs",       "raster",
    "depth stencil", "blend",     "vertex input",   "resource tables", "transform feedback"};

/// Word 1 of a StreamKindBlocks entry: the kinds sent. Their StateChanges follow, then the words
/// of each of them (block_delta.h).
constexpr std::size_t HeaderWords = 2 + sizeof(StateChanges) / 4;

constexpr std::array<std::size_t, NumBlockKinds> KindMaxWords =
    []<typename... Blocks>(const std::tuple<Blocks...>*) {
        return std::array<std::size_t, NumBlockKinds>{MaxBlockWords<Blocks>()...};
    }(static_cast<const BlockTypes*>(nullptr));

constexpr std::size_t KindIndex(KindMask bit) {
    return static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(bit)));
}

constexpr BlockKind KindOf(KindMask bit) {
    return static_cast<BlockKind>(KindIndex(bit));
}

/// Calls func.operator()<Block>(kind) for each kind of block
template <typename Func>
void ForEachKind(Func&& func) {
    [&func]<std::size_t... Kinds>(std::index_sequence<Kinds...>) {
        (func.template operator()<std::tuple_element_t<Kinds, BlockTypes>>(Kinds), ...);
    }(std::make_index_sequence<NumBlockKinds>{});
}

/// Where a draw has the block of each kind
constexpr std::tuple DRAW_BLOCKS{
    &DrawBlocks::targets,       &DrawBlocks::viewports,    &DrawBlocks::vertex_buffers,
    &DrawBlocks::programs,      &DrawBlocks::raster,       &DrawBlocks::depth_stencil,
    &DrawBlocks::blend,         &DrawBlocks::vertex_input, &DrawBlocks::resource_tables,
    &DrawBlocks::transform_feedback};

/// One block entry or emit in 64 is timed: two clock reads each would weigh on the cost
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
};

/// GPU thread
struct Stats {
    std::uint64_t frames = 0;
    Counter draws;
    Counter applies;
    Timer apply_time;
    std::array<Counter, NumBlockKinds> mismatches{}; ///< verify: decode block != registers
    std::array<Counter, NumBlockKinds> backend_mismatches{}; ///< verify: backend state differs
    std::array<Counter, NumBlockKinds> missed_changes{}; ///< verify: differences not in the changes
    std::uint64_t frame_commands = 0; ///< draws in the current frame, all channels
    std::uint64_t window_commands_max = 0;
};

// Each written by one thread
alignas(64) constinit DecodeStats DECODE_STATS;
alignas(64) constinit Stats STATS;

std::string Report(Stats& s) {
    const DecodeStats& d = DECODE_STATS;
    const double draws = static_cast<double>(std::max<std::uint64_t>(s.draws.Get(), 1));
    const double decode =
        d.emit_time.Average() * static_cast<double>(d.emits.Get()) / draws;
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
                           s.mismatches[i].Get(), s.backend_mismatches[i].Get(), s.missed_changes[i].Get());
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

RegisterUseTable DecodeRegisterUses() {
    struct Storage {
        std::array<std::uint8_t, Maxwell::NUM_REGS> indices;
        std::array<RegisterUse, 256> uses; ///< the first one is 0
    };
    static const Storage storage = [] {
        Storage table{};
        const std::array<RegisterUse, Maxwell::NUM_REGS> uses = LoweredRegisterUses();
        std::size_t count = 1;
        for (std::size_t method = 0; method < Maxwell::NUM_REGS; ++method) {
            std::size_t index = 0;
            while (index < count && table.uses[index] != uses[method]) {
                ++index;
            }
            ASSERT(index < table.uses.size());
            table.uses[index] = uses[method];
            table.indices[method] = static_cast<std::uint8_t>(index);
            count = std::max(count, index + 1);
        }
        return table;
    }();
    return {storage.indices.data(), storage.uses.data()};
}

const bool MODE_COLLECT_STATS = Options::MODE == Mode::Verify || ReportPath() != nullptr;

inline bool CollectStats() {
    return MODE_COLLECT_STATS;
}

/// Times 1 in 64 calls when stats are collected; a no-op otherwise.
class ScopedTimer {
public:
    ScopedTimer(Timer& timer_, std::uint64_t count) : timer{timer_} {
        if (CollectStats() && (count & TIMED_MASK) == 0) [[unlikely]] {
            active = true;
            start = Clock::now();
        }
    }
    ~ScopedTimer() {
        if (active) [[unlikely]] {
            timer.samples.Add();
            timer.nanoseconds.Add(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start)
                    .count()));
        }
    }

private:
    Timer& timer;
    Clock::time_point start{};
    bool active = false;
};

void OnFrame() {
    if (!CollectStats()) [[likely]] {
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

template <typename Block>
std::uint32_t* DecodeFrontend::Send(KindMask bit, const LoweringSource& source,
                                    RegisterUse written, StateChanges& changes,
                                    std::uint32_t* words) {
    const bool first = (valid & bit) == 0;
    Block& sent = std::get<Block>(blocks);
    if constexpr (HasParts<Block>) {
        // The blocks that change most often, and few of their parts do
        const std::uint32_t parts = std::is_same_v<Block, VertexBuffersBlock>
                                        ? BuffersOf(written)
                                        : AttributesOf(written);
        std::uint32_t changed = LowerParts(source, first ? ~0U : parts, sent, changes);
        if (first) {
            changed = ~0U;
        } else if (changed == 0) {
            return words;
        }
        words = WriteParts(sent, changed, words);
    } else {
        if constexpr (std::is_same_v<Block, TransformFeedbackBlock>) {
            if (!first && source.regs.transform_feedback_enabled == 0 && sent.enable == 0) {
                return words;
            }
        }
        Block block;
        std::memset(&block, 0, sizeof(block));
        Lower(source, block);
        if (!first) {
            if (std::memcmp(&block, &sent, sizeof(Block)) == 0) {
                return words;
            }
            changes.Add(ChangesBetween(sent, block));
        }
        std::memcpy(&sent, &block, sizeof(Block));
        words = WriteBlock(block, words);
    }
    if (first) {
        changes.Add(AllChanges(KindOf(bit)));
        valid |= bit;
    }
    if (CollectStats()) [[unlikely]] {
        DECODE_STATS.sent[KindIndex(bit)].Add();
    }
    return words;
}

std::uint32_t* DecodeFrontend::SendKind(std::size_t kind, const LoweringSource& source,
                                        RegisterUse written, StateChanges& changes,
                                        std::uint32_t* words) {
    const KindMask bit = KindBit(static_cast<BlockKind>(kind));
    switch (static_cast<BlockKind>(kind)) {
    case BlockKind::Targets:
        return Send<TargetsBlock>(bit, source, written, changes, words);
    case BlockKind::Viewports:
        return Send<ViewportsBlock>(bit, source, written, changes, words);
    case BlockKind::VertexBuffers:
        return Send<VertexBuffersBlock>(bit, source, written, changes, words);
    case BlockKind::Programs:
        return Send<ProgramsBlock>(bit, source, written, changes, words);
    case BlockKind::Raster:
        return Send<RasterBlock>(bit, source, written, changes, words);
    case BlockKind::DepthStencil:
        return Send<DepthStencilBlock>(bit, source, written, changes, words);
    case BlockKind::Blend:
        return Send<BlendBlock>(bit, source, written, changes, words);
    case BlockKind::VertexInput:
        return Send<VertexInputBlock>(bit, source, written, changes, words);
    case BlockKind::ResourceTables:
        return Send<ResourceTablesBlock>(bit, source, written, changes, words);
    case BlockKind::TransformFeedback:
        return Send<TransformFeedbackBlock>(bit, source, written, changes, words);
    case BlockKind::Count:
        break;
    }
    return words;
}

bool DecodeFrontend::Emit(const MaxwellRegs& regs, KindMask build, RegisterUse written,
                          Tegra::Engines::WordStream& stream) {
    DecodeStats& d = DECODE_STATS;
    const ScopedTimer timer{d.emit_time, CollectStats() ? d.emits.Get() : 1ULL};
    const LoweringSource source{regs, program_table, program_names};
    std::size_t reserve_words = HeaderWords;
    for (KindMask pending = build; pending != 0; pending &= static_cast<KindMask>(pending - 1)) {
        reserve_words += KindMaxWords[static_cast<std::size_t>(std::countr_zero(pending))];
    }
    std::uint32_t* const entry = stream.Reserve(reserve_words);
    std::uint32_t* next = entry + HeaderWords;
    StateChanges changes{};
    std::uint32_t sent = 0;
    for (KindMask pending = build; pending != 0; pending &= static_cast<KindMask>(pending - 1)) {
        const std::size_t kind = static_cast<std::size_t>(std::countr_zero(pending));
        std::uint32_t* const end = SendKind(kind, source, written, changes, next);
        sent |= end != next ? KindBit(static_cast<BlockKind>(kind)) : 0;
        next = end;
    }
    if (sent == 0) {
        return false;
    }
    const std::size_t words = static_cast<std::size_t>(next - entry);
    entry[0] = StreamKindBlocks | static_cast<std::uint32_t>((words - 1) << 8);
    entry[1] = sent;
    std::memcpy(entry + 2, &changes, sizeof(changes));
    stream.Commit(next);
    if (CollectStats()) [[unlikely]] {
        d.emits.Add();
    }
    return true;
}

void DecodeFrontend::Reset() {
    valid = 0;
}

BlockIds::BlockIds() {
    static std::atomic<BlockId> instances{0};
    base = (BlockId{1} + (instances.fetch_add(1, std::memory_order_relaxed) % 0x7FFF)) << 48;
}

MaxwellFrontend::MaxwellFrontend(const MaxwellRegs& regs_) : regs{regs_} {
    LOG_INFO(HW_GPU, "GPU IR: on{}", GetMode() == Mode::Verify ? ", verified" : "");
    draw_blocks.program_table = &program_table;
    // Their id 0 tells there is none yet
    ForEachKind([this]<typename Block>(std::size_t) {
        draw_blocks.*std::get<const Block * DrawBlocks::*>(DRAW_BLOCKS) = &std::get<Block>(blocks);
    });
}

void MaxwellFrontend::Reset() {
    draw_blocks.command.blocks = {};
    index_range_known = false;
    verified.reset();
}

const std::uint32_t* MaxwellFrontend::ApplyKind(std::size_t kind, const std::uint32_t* next) {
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

void MaxwellFrontend::Apply(const std::uint32_t* words, std::uint32_t count) {
    Stats& s = STATS;
    const ScopedTimer timer{s.apply_time, CollectStats() ? s.applies.Get() : 1ULL};
    StateChanges sent_changes;
    std::memcpy(&sent_changes, words + 1, sizeof(sent_changes));
    changes.Add(sent_changes);
    // The words here start after the header of the stream entry
    const std::uint32_t* next = words + HeaderWords - 1;
    for (KindMask pending = static_cast<KindMask>(words[0]); pending != 0;
         pending &= static_cast<KindMask>(pending - 1)) {
        const std::size_t kind = static_cast<std::size_t>(std::countr_zero(pending));
        next = ApplyKind(kind, next);
        draw_blocks.command.blocks[kind] = id_source.Next();
    }
    ASSERT(static_cast<std::uint32_t>(next - words) == count);
    if (CollectStats()) [[unlikely]] {
        s.applies.Add();
    }
}

void MaxwellFrontend::Update() {
    if (GetMode() == Mode::Verify) [[unlikely]] {
        Verify();
    }
}

void MaxwellFrontend::Verify() {
    if (!verified) {
        // The first blocks have all their groups in the changes
        verified = std::make_unique<Verified>();
    }
    const LoweringSource source{regs, program_table, verified->program_names};
    ForEachKind([&]<typename Block>(std::size_t kind) {
        const Block& block = std::get<Block>(blocks);
        Block expected;
        std::memset(&expected, 0, sizeof(expected));
        Lower(source, expected);
        if (std::memcmp(&expected, &block, sizeof(Block)) != 0) {
            if (STATS.mismatches[kind].Get() == 0) {
                LOG_WARNING(HW_GPU, "GPU IR: the {} block differs from the registers",
                            KIND_NAMES[kind]);
            }
            STATS.mismatches[kind].Add();
        }
        // The backend took the changes at the last draw: these are the ones since then
        Block& last = std::get<Block>(verified->blocks);
        if (!changes.Covers(ChangesBetween(last, block))) {
            STATS.missed_changes[kind].Add();
        }
        std::memcpy(&last, &block, sizeof(Block));
    });
}

void MaxwellFrontend::OnDraw(const DrawArgs& args, std::span<const std::uint8_t> inline_indices) {
    Update();
    if (CollectStats()) [[unlikely]] {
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

void MaxwellFrontend::OnIndirectDraw(const DrawArgs& args, const IndirectArgs& indirect) {
    OnDraw(args);
    draw_blocks.command.indirect = indirect;
}

} // namespace VideoCommon::IR
