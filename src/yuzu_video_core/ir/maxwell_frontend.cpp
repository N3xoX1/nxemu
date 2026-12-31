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
#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/switch2.h"

namespace VideoCommon::IR {
namespace {

using Tegra::Engines::Maxwell3D;
using Maxwell = Maxwell3D::Regs;
using Clock = std::chrono::steady_clock;

constexpr std::uint64_t REPORT_FRAMES = 600;
constexpr std::array<const char*, NumBlockKinds> KIND_NAMES{
    "targets",       "viewports", "vertex buffers", "programs",       "raster",
    "depth stencil", "blend",     "vertex input",   "resource tables", "transform feedback"};

/// Word 1 of a StreamKindBlocks entry: the kinds sent, then the unknown and the confirmed ones.
/// The StateChanges of the kinds sent follow, then the words of each of them (block_delta.h).
constexpr std::uint32_t MaskBits = 10;
constexpr std::size_t HeaderWords = 2 + sizeof(StateChanges) / 4;
static_assert(NumBlockKinds <= MaskBits);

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
    Counter unknown; ///< kinds sent as unknown
};

/// GPU thread
struct Stats {
    std::uint64_t frames = 0;
    Counter draws;
    Counter applies;
    Timer apply_time;
    std::array<Counter, NumBlockKinds> built{};      ///< built on the GPU thread
    std::array<Counter, NumBlockKinds> mismatches{}; ///< verify: decode block != registers
    std::array<Counter, NumBlockKinds> backend_mismatches{}; ///< verify: backend state differs
    std::array<Counter, NumBlockKinds> missed_changes{}; ///< verify: differences not in the changes
    std::uint64_t frame_commands = 0; ///< draws in the current frame, all channels
    std::uint64_t window_commands_max = 0;
};

// Each written by one thread
alignas(64) constinit DecodeStats DECODE_STATS;
alignas(64) constinit Stats STATS;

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
    out += fmt::format("  kinds sent as unknown by decode: {}\n", d.unknown.Get());

    for (std::size_t i = 0; i < NumBlockKinds; ++i) {
        out += fmt::format("  {}: sent by decode on {:.1f} % of draws, built on the GPU thread "
                           "{} times, differing from the GPU thread registers {}, backend state "
                           "differing from them {}, changes missed {}\n",
                           KIND_NAMES[i], 100.0 * static_cast<double>(d.sent[i].Get()) / draws,
                           s.built[i].Get(), s.mismatches[i].Get(),
                           s.backend_mismatches[i].Get(), s.missed_changes[i].Get());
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

std::array<RegisterUse, Maxwell::NUM_REGS> MakeRegisterUses(bool is_ampere) {
    std::array<RegisterUse, Maxwell::NUM_REGS> table = LoweredRegisterUses(is_ampere);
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
    // Methods that may flush a queued deferred instanced draw (ProcessQueryCondition)
    for (const std::size_t method :
         {MAXWELL3D_REG_INDEX(render_enable.address_high),
          MAXWELL3D_REG_INDEX(render_enable.address_low),
          MAXWELL3D_REG_INDEX(render_enable_override), MAXWELL3D_REG_INDEX(render_enable.mode)}) {
        table[method] |= DeferredFlushBit;
    }
    for (const std::size_t method :
         {MAXWELL3D_REG_INDEX(clear_surface), MAXWELL3D_REG_INDEX(draw_texture.src_y0)}) {
        table[method] |= StateUseBit;
    }
    // Plain IR registers whose consumers only read the lowered blocks: decode can omit their
    // StreamRegs transport when no GPU-thread observer or side effect needs Maxwell3D::regs.
    // Programs and TransformFeedback are excluded because HLE macros write them on the GPU thread.
    constexpr RegisterUse NoElideMask =
        KindBit(BlockKind::Programs) | KindBit(BlockKind::TransformFeedback) | DrawMethodBit |
        DeferredFlushBit | StateUseBit;
    for (std::size_t method = 0; method < Maxwell::NUM_REGS; ++method) {
        if ((table[method] & AllKinds) != 0 && (table[method] & NoElideMask) == 0) {
            table[method] |= IrOnlyBit;
        }
    }
    // Registers still read directly from Maxwell3D::regs on the GPU thread (LowerClear,
    // DrawTexture, HLE_MultiLayerClear, HLE_ConservativeRaster).
    const auto clear_elide = [&table](std::size_t first, std::size_t bytes) {
        for (std::size_t i = first; i < first + (bytes + 3) / 4; ++i) {
            table[i] &= ~RegisterUse{IrOnlyBit};
        }
    };
#define IR_KEEP_REG(field)                                                                         \
    clear_elide(MAXWELL3D_REG_INDEX(field), sizeof(static_cast<const Maxwell*>(nullptr)->field))
    IR_KEEP_REG(window_origin);
    IR_KEEP_REG(surface_clip);
    IR_KEEP_REG(rt_control);
    IR_KEEP_REG(conservative_raster_enable);
#undef IR_KEEP_REG
    for (std::size_t i = 0; i < Maxwell::NumRenderTargets; ++i) {
        const std::size_t depth =
            MAXWELL3D_REG_INDEX(rt) +
            (i * sizeof(Maxwell::RenderTargetConfig) +
             offsetof(Maxwell::RenderTargetConfig, depth)) /
                4;
        table[depth] &= ~RegisterUse{IrOnlyBit};
    }
    return table;
}

} // namespace

namespace Options {
namespace {
bool IsOn(const char* name) {
    const char* const value = std::getenv(name);
    return value != nullptr && *value != 0 && std::strcmp(value, "0") != 0;
}

Mode ReadMode() {
    const char* const value = std::getenv("NXEMU_GPU_IR");
    return value != nullptr && std::strcmp(value, "verify") == 0 ? Mode::Verify : Mode::On;
}
} // namespace

const Mode MODE = ReadMode();
const bool STRESS = IsOn("NXEMU_GPU_IR_STRESS");
} // namespace Options

void ReportBackendMismatch(BlockKind kind) {
    Counter& counter = STATS.backend_mismatches[static_cast<std::size_t>(kind)];
    if (counter.Get() == 0) {
        LOG_WARNING(HW_GPU, "GPU IR: {} from the block differ from the registers",
                    KIND_NAMES[static_cast<std::size_t>(kind)]);
    }
    counter.Add();
}

const RegisterUse* RegisterUses() {
    static const std::array<RegisterUse, Maxwell::NUM_REGS> maxwell_table = MakeRegisterUses(false);
    static const std::array<RegisterUse, Maxwell::NUM_REGS> ampere_table = MakeRegisterUses(true);
    return Tegra::IsSwitch2Gpu() ? ampere_table.data() : maxwell_table.data();
}

namespace {
struct DecodeUseStorage {
    std::array<std::uint8_t, Maxwell::NUM_REGS> indices;
    std::array<RegisterUse, 256> uses; ///< the first one is 0
};

DecodeUseStorage MakeDecodeUseStorage(const RegisterUse* uses) {
    DecodeUseStorage table{};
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
}
} // Anonymous namespace

RegisterUseTable DecodeRegisterUses() {
    static const DecodeUseStorage maxwell_storage = MakeDecodeUseStorage(MakeRegisterUses(false).data());
    static const DecodeUseStorage ampere_storage = MakeDecodeUseStorage(MakeRegisterUses(true).data());
    const DecodeUseStorage& storage = Tegra::IsSwitch2Gpu() ? ampere_storage : maxwell_storage;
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
        const bool all = first || (all_parts & bit) != 0;
        const std::uint32_t parts = std::is_same_v<Block, VertexBuffersBlock>
                                        ? BuffersOf(written)
                                        : AttributesOf(written);
        std::uint32_t changed = LowerParts(source, all ? ~0U : parts, sent, changes);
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

bool DecodeFrontend::Emit(const MaxwellRegs& regs, KindMask build, KindMask unknown,
                          RegisterUse written, Tegra::Engines::WordStream& stream) {
    if ((build | unknown) == 0) {
        return false;
    }
    DecodeStats& d = DECODE_STATS;
    if (Stress() && ++stress_count % 3 == 0) [[unlikely]] {
        unknown |= build;
        build = 0;
    }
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
    all_parts = static_cast<KindMask>((all_parts & ~build) | unknown);
    // Built and unchanged: the GPU thread registers hold the block decode sent last
    const KindMask confirmed = static_cast<KindMask>(build & ~sent);
    const std::size_t words = static_cast<std::size_t>(next - entry);
    entry[0] = StreamKindBlocks | static_cast<std::uint32_t>((words - 1) << 8);
    entry[1] = sent | static_cast<std::uint32_t>(unknown) << MaskBits |
               static_cast<std::uint32_t>(confirmed) << (2 * MaskBits);
    std::memcpy(entry + 2, &changes, sizeof(changes));
    stream.Commit(next);
    if (CollectStats()) [[unlikely]] {
        d.unknown.Add(static_cast<std::uint64_t>(std::popcount(static_cast<unsigned>(unknown))));
        d.emits.Add();
    }
    return true;
}

void DecodeFrontend::Reset() {
    valid = 0;
    all_parts = 0;
}

BlockIds::BlockIds() {
    static std::atomic<BlockId> instances{0};
    base = (BlockId{1} + (instances.fetch_add(1, std::memory_order_relaxed) % 0x7FFF)) << 48;
}

MaxwellFrontend::MaxwellFrontend(const MaxwellRegs& regs_) : regs{regs_} {
    LOG_INFO(HW_GPU, "GPU IR: on{}{}", GetMode() == Mode::Verify ? ", verified" : "",
             Stress() ? ", stress test of the rare paths" : "");
    draw_blocks.program_table = &program_table;
    // Never null, even before the first block: its id 0 tells there is none yet
    ForEachKind([this]<typename Block>(std::size_t) {
        Current<Block>() = &std::get<Block>(built_blocks);
    });
}

void MaxwellFrontend::Reset() {
    draw_blocks.command.blocks = {};
    from_decode = 0;
    rebuild = AllKinds;
    index_range_known = false;
    verified_blocks.reset();
}

template <typename Block>
const Block*& MaxwellFrontend::Current() {
    return draw_blocks.*std::get<const Block * DrawBlocks::*>(DRAW_BLOCKS);
}

template <typename Block>
void MaxwellFrontend::Replace(std::size_t kind, const Block& block) {
    BlockId& id = draw_blocks.command.blocks[kind];
    const Block*& current = Current<Block>();
    changes.Add(id != 0 ? ChangesBetween(*current, block)
                        : AllChanges(static_cast<BlockKind>(kind)));
    current = &block;
    id = id_source.Next();
}

const std::uint32_t* MaxwellFrontend::ApplyKind(std::size_t kind, KindMask sent,
                                                const StateChanges& sent_changes,
                                                bool merge_changes_here,
                                                const std::uint32_t* next) {
    const KindMask bit = KindBit(static_cast<BlockKind>(kind));
    const auto apply_block = [&]<typename Block>() {
        Block& block = std::get<Block>(decode_blocks);
        if ((sent & bit) != 0) {
            next = ReadBlock(block, next);
        }
        if ((from_decode & bit) == 0) {
            // This side built one since
            Replace(kind, block);
            from_decode |= bit;
        } else if ((sent & bit) != 0) {
            if (merge_changes_here) {
                changes.Add(sent_changes.Only(static_cast<BlockKind>(kind)));
            }
            draw_blocks.command.blocks[kind] = id_source.Next();
        }
    };
    switch (static_cast<BlockKind>(kind)) {
    case BlockKind::Targets:
        apply_block.template operator()<TargetsBlock>();
        break;
    case BlockKind::Viewports:
        apply_block.template operator()<ViewportsBlock>();
        break;
    case BlockKind::VertexBuffers:
        apply_block.template operator()<VertexBuffersBlock>();
        break;
    case BlockKind::Programs:
        apply_block.template operator()<ProgramsBlock>();
        break;
    case BlockKind::Raster:
        apply_block.template operator()<RasterBlock>();
        break;
    case BlockKind::DepthStencil:
        apply_block.template operator()<DepthStencilBlock>();
        break;
    case BlockKind::Blend:
        apply_block.template operator()<BlendBlock>();
        break;
    case BlockKind::VertexInput:
        apply_block.template operator()<VertexInputBlock>();
        break;
    case BlockKind::ResourceTables:
        apply_block.template operator()<ResourceTablesBlock>();
        break;
    case BlockKind::TransformFeedback:
        apply_block.template operator()<TransformFeedbackBlock>();
        break;
    case BlockKind::Count:
        break;
    }
    return next;
}

void MaxwellFrontend::Apply(const std::uint32_t* words, std::uint32_t count) {
    Stats& s = STATS;
    const ScopedTimer timer{s.apply_time, CollectStats() ? s.applies.Get() : 1ULL};
    const KindMask sent = static_cast<KindMask>(words[0] & AllKinds);
    const KindMask unknown = static_cast<KindMask>((words[0] >> MaskBits) & AllKinds);
    const KindMask confirmed = static_cast<KindMask>((words[0] >> (2 * MaskBits)) & AllKinds);
    const KindMask active = static_cast<KindMask>(sent | (confirmed & ~from_decode));
    if (active != 0) [[likely]] {
        StateChanges sent_changes;
        std::memcpy(&sent_changes, words + 1, sizeof(sent_changes));
        // The words here start after the header of the stream entry
        const std::uint32_t* next = words + HeaderWords - 1;
        // When decode already owns every sent kind, sent_changes applies as a whole
        const bool all_sent_from_decode = (sent & ~from_decode) == 0;
        if (all_sent_from_decode && sent != 0) [[likely]] {
            changes.Add(sent_changes);
        }
        // The blocks of these kinds hold what this side's registers hold here, HLE writes included:
        // decode marks the kinds an HLE macro changes, or sends them as unknown
        for (KindMask pending = active; pending != 0; pending &= static_cast<KindMask>(pending - 1)) {
            const std::size_t kind = static_cast<std::size_t>(std::countr_zero(pending));
            next = ApplyKind(kind, sent, sent_changes, !all_sent_from_decode, next);
        }
        ASSERT(static_cast<std::uint32_t>(next - words) == count);
    } else {
        ASSERT(count == HeaderWords - 1);
    }
    rebuild = static_cast<KindMask>((rebuild & ~(sent | confirmed)) | unknown);
    if (CollectStats()) [[unlikely]] {
        s.applies.Add();
    }
}

template <typename Block>
void MaxwellFrontend::Refresh(std::size_t kind, const LoweringSource& source) {
    Block block;
    std::memset(&block, 0, sizeof(block));
    Lower(source, block);
    Stats& s = STATS;
    const KindMask bit = KindBit(static_cast<BlockKind>(kind));
    const bool same = draw_blocks.command.blocks[kind] != 0 &&
                      std::memcmp(&block, Current<Block>(), sizeof(Block)) == 0;
    if (CollectStats()) [[unlikely]] {
        if ((rebuild & bit) != 0) {
            s.built[kind].Add();
        } else if (!same) {
            s.mismatches[kind].Add();
        }
    }
    if (same) {
        return;
    }
    // The current block may be the one built here before: compared before it is written
    Block& built = std::get<Block>(built_blocks);
    Replace(kind, block);
    std::memcpy(&built, &block, sizeof(Block));
    Current<Block>() = &built;
    from_decode = static_cast<KindMask>(from_decode & ~bit);
}

void MaxwellFrontend::RefreshKind(std::size_t kind, const LoweringSource& source) {
    switch (static_cast<BlockKind>(kind)) {
    case BlockKind::Targets:
        Refresh<TargetsBlock>(kind, source);
        break;
    case BlockKind::Viewports:
        Refresh<ViewportsBlock>(kind, source);
        break;
    case BlockKind::VertexBuffers:
        Refresh<VertexBuffersBlock>(kind, source);
        break;
    case BlockKind::Programs:
        Refresh<ProgramsBlock>(kind, source);
        break;
    case BlockKind::Raster:
        Refresh<RasterBlock>(kind, source);
        break;
    case BlockKind::DepthStencil:
        Refresh<DepthStencilBlock>(kind, source);
        break;
    case BlockKind::Blend:
        Refresh<BlendBlock>(kind, source);
        break;
    case BlockKind::VertexInput:
        Refresh<VertexInputBlock>(kind, source);
        break;
    case BlockKind::ResourceTables:
        Refresh<ResourceTablesBlock>(kind, source);
        break;
    case BlockKind::TransformFeedback:
        Refresh<TransformFeedbackBlock>(kind, source);
        break;
    case BlockKind::Count:
        break;
    }
}

ClearCommand MaxwellFrontend::OnClear(std::uint32_t layers) {
    Update();
    return LowerClear(regs, layers);
}

void MaxwellFrontend::Update() {
    const bool verify = GetMode() == Mode::Verify;
    if (rebuild == 0 && !verify) [[likely]] {
        return;
    }
    const LoweringSource source{regs, program_table, program_names};
    if (verify) [[unlikely]] {
        ForEachKind([&]<typename Block>(std::size_t kind) { Refresh<Block>(kind, source); });
        rebuild = 0;
        VerifyChanges();
        return;
    }
    for (KindMask pending = rebuild; pending != 0; pending &= static_cast<KindMask>(pending - 1)) {
        RefreshKind(static_cast<std::size_t>(std::countr_zero(pending)), source);
    }
    rebuild = 0;
}

void MaxwellFrontend::VerifyChanges() {
    if (!verified_blocks) {
        // The first blocks have all their groups in the changes
        verified_blocks = std::make_unique<BlockTypes>();
    }
    // The backend took the changes at the last draw: these are the ones since then
    ForEachKind([this]<typename Block>(std::size_t kind) {
        Block& verified = std::get<Block>(*verified_blocks);
        const Block& block = *Current<Block>();
        if (!changes.Covers(ChangesBetween(verified, block))) {
            STATS.missed_changes[kind].Add();
        }
        std::memcpy(&verified, &block, sizeof(Block));
    });
}

void MaxwellFrontend::OnDraw(const Tegra::Engines::DrawManager::State& draw,
                             bool host_draw_parameters, bool indexed,
                             std::uint32_t instance_count) {
    BeginDraw();
    DrawArgs& args = SetArgs(draw, host_draw_parameters, indexed, instance_count);
    if (!indexed) {
        args.first = draw.vertex_buffer.first;
        args.count = draw.vertex_buffer.count;
    }
}

void MaxwellFrontend::OnIndirectDraw(const Tegra::Engines::DrawManager::State& draw,
                                     bool host_draw_parameters, bool indexed) {
    BeginDraw();
    SetArgs(draw, host_draw_parameters, indexed, 0);
}

void MaxwellFrontend::BeginDraw() {
    if (Stress() && ++stress_count % 5 == 0) [[unlikely]] {
        rebuild = AllKinds;
    }
    Update();
    if (CollectStats()) [[unlikely]] {
        Stats& s = STATS;
        ++s.frame_commands;
        s.draws.Add();
    }
}

DrawArgs& MaxwellFrontend::SetArgs(const Tegra::Engines::DrawManager::State& draw,
                                   bool host_draw_parameters, bool indexed,
                                   std::uint32_t instance_count) {
    DrawArgs& args = draw_blocks.command.args;
    args.topology = ToTopology(draw.topology);
    args.indexed = indexed ? 1 : 0;
    args.base_instance = draw.base_instance;
    args.instance_count = instance_count;
    args.host_draw_parameters = host_draw_parameters ? 1 : 0;
    if (indexed) {
        SetIndexArgs(draw);
        return args;
    }
    index_range_known = false;
    draw_blocks.command.inline_indices = {};
    args.index_address = 0;
    args.index_limit = 0;
    args.index_format = IndexFormat::U8;
    args.first = 0;
    args.count = 0;
    args.base_vertex = 0;
    return args;
}

void MaxwellFrontend::SetIndexArgs(const Tegra::Engines::DrawManager::State& draw) {
    DrawArgs& args = draw_blocks.command.args;
    const bool is_inline = !draw.inline_index_draw_indexes.empty();
    const GpuAddress address = is_inline ? 0 : draw.index_buffer.StartAddress();
    const GpuAddress limit = is_inline ? 0 : draw.index_buffer.EndAddress();
    const IndexFormat format = ToIndexFormat(draw.index_buffer.format);
    const bool same = index_range_known && args.index_address == address &&
                      args.index_limit == limit && args.index_format == format &&
                      args.first == draw.index_buffer.first &&
                      args.count == draw.index_buffer.count;
    changes.AddIf(!same, StateGroup::IndexBuffer);
    // Inline indices are other data on each draw
    index_range_known = !is_inline;
    draw_blocks.command.inline_indices = draw.inline_index_draw_indexes;
    args.index_address = address;
    args.index_limit = limit;
    args.index_format = format;
    args.first = draw.index_buffer.first;
    args.count = draw.index_buffer.count;
    args.base_vertex = static_cast<std::int32_t>(draw.base_index);
}

} // namespace VideoCommon::IR
