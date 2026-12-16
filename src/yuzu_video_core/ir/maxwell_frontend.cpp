// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_video_core/ir/maxwell_frontend.h"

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

namespace VideoCommon::IR {
namespace {

using Tegra::Engines::Maxwell3D;
using Maxwell = Maxwell3D::Regs;
using Clock = std::chrono::steady_clock;

constexpr std::uint64_t REPORT_FRAMES = 600;
constexpr std::array<const char*, NumBlockKinds> KIND_NAMES{
    "targets",       "viewports", "vertex buffers", "programs",       "raster",
    "depth stencil", "blend",     "vertex input",   "resource tables"};

/// Word 1 of a StreamKindBlocks entry: the kinds sent, then the unknown and the confirmed ones.
/// The StateChanges of the kinds sent follow. With NewChunkBit, the address of the chunk of the
/// decode arena the blocks are in from now on is next. Then SentWords words for each kind sent:
/// the id of the block and its offset in the chunk.
constexpr std::uint32_t MaskBits = 10;
constexpr std::uint32_t NewChunkBit = 1U << 31;
constexpr std::size_t ChangesWords = sizeof(StateChanges) / 4;
constexpr std::size_t ChunkWords = sizeof(BlockArena::Chunk*) / 4;
constexpr std::size_t SentWords = 3;
static_assert(NumBlockKinds <= MaskBits);

/// A chunk of the decode arena starts with the blocks sent last, in BlockKind order
constexpr std::array<std::size_t, NumBlockKinds + 1> CHUNK_START =
    []<typename... Blocks>(const std::tuple<Blocks...>*) {
        std::array<std::size_t, NumBlockKinds + 1> offsets{};
        std::size_t kind = 0;
        ((offsets[kind + 1] = offsets[kind] + BlockArena::Padded<Blocks>(), ++kind), ...);
        return offsets;
    }(static_cast<const BlockTypes*>(nullptr));
/// Room for one block of each kind
constexpr std::size_t AllBlocksBytes = CHUNK_START[NumBlockKinds];
static_assert(AllBlocksBytes * 4 <= BlockArena::ChunkBytes);

/// Calls func(slot, bit of its kind) for each kind of block, in BlockKind order
template <typename Slots, typename Func>
void ForEachSlot(Slots& slots, Func&& func) {
    [&]<std::size_t... kinds>(std::index_sequence<kinds...>) {
        (func(std::get<kinds>(slots), static_cast<KindMask>(1U << kinds)), ...);
    }(std::make_index_sequence<NumBlockKinds>{});
}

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
    &DrawBlocks::blend,         &DrawBlocks::vertex_input, &DrawBlocks::resource_tables};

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
    std::array<Counter, NumBlockKinds> missed_changes{}; ///< verify: differences not in the changes
    std::uint64_t frame_commands = 0; ///< direct draws in the current frame, all channels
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
                           "differing from the old path {}, changes missed {}\n",
                           KIND_NAMES[i], 100.0 * static_cast<double>(d.sent[i].Get()) / draws,
                           s.built[i].Get(), s.mismatches[i].Get(),
                           s.backend_mismatches[i].Get(), s.missed_changes[i].Get());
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

std::array<RegisterUse, Maxwell::NUM_REGS> MakeRegisterUses() {
    std::array<RegisterUse, Maxwell::NUM_REGS> table = LoweredRegisterUses();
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
    if (!IsOn("NXEMU_GPU_IR")) {
        return Mode::Off;
    }
    return std::strcmp(std::getenv("NXEMU_GPU_IR"), "verify") == 0 ? Mode::Verify : Mode::Build;
}
} // namespace

const Mode MODE = ReadMode();
const bool USE_BLOCKS = MODE != Mode::Off && IsOn("NXEMU_GPU_IR_USE");
const bool STRESS = MODE != Mode::Off && IsOn("NXEMU_GPU_IR_STRESS");
} // namespace Options

void ReportBackendMismatch(BlockKind kind) {
    Counter& counter = STATS.backend_mismatches[static_cast<std::size_t>(kind)];
    if (counter.Get() == 0) {
        LOG_WARNING(HW_GPU, "GPU IR: {} from the block differ from the old path",
                    KIND_NAMES[static_cast<std::size_t>(kind)]);
    }
    counter.Add();
}

const RegisterUse* RegisterUses() {
    static const std::array<RegisterUse, Maxwell::NUM_REGS> table =
        GetMode() == Mode::Off ? std::array<RegisterUse, Maxwell::NUM_REGS>{}
                               : MakeRegisterUses();
    return table.data();
}

void OnFrame() {
    if (GetMode() == Mode::Off) {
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
std::uint32_t* DecodeFrontend::Send(Slot<Block>& slot, KindMask bit, const LoweringSource& source,
                                    std::uint32_t parts, StateChanges& changes,
                                    std::uint32_t* words) {
    const bool resend = (forced & bit) != 0 || slot.id == 0;
    StateChanges block_changes = AllChanges(KindOf(bit));
    Block& block = *arena.Next<Block>();
    if constexpr (std::is_same_v<Block, VertexBuffersBlock> ||
                  std::is_same_v<Block, VertexInputBlock>) {
        // The blocks that change most often, and few of their parts do
        const StateChanges updated =
            LowerParts(source, *slot.block, resend ? ~0U : parts, block);
        if (!resend && updated.groups == 0) {
            return words;
        }
        if (slot.id != 0) {
            block_changes = updated;
        }
    } else {
        std::memset(&block, 0, sizeof(block));
        Lower(source, block);
        if (slot.id != 0) {
            const bool same = std::memcmp(&block, slot.block, sizeof(Block)) == 0;
            if (same && !resend) {
                return words;
            }
            if (same || !std::has_single_bit(block_changes.groups)) {
                block_changes = ChangesBetween(*slot.block, block);
            }
        }
    }
    changes.Add(block_changes);
    slot.block = &block;
    slot.id = id_source.Next();
    words[0] = static_cast<std::uint32_t>(slot.id);
    words[1] = static_cast<std::uint32_t>(slot.id >> 32);
    words[2] = arena.Commit<Block>();
    DECODE_STATS.sent[KindIndex(bit)].Add();
    return words + SentWords;
}

void DecodeFrontend::NextChunk() {
    // The chunk the blocks are in stays readable until the next call
    arena.NextChunk();
    new_chunk = true;
    ForEachSlot(slots, [this]<typename Block>(Slot<Block>& slot, KindMask) {
        slot.block = arena.Place(slot.block != nullptr ? *slot.block : Block{});
    });
}

bool DecodeFrontend::Emit(const Tegra::Engines::Maxwell3D& maxwell3d, KindMask build,
                          KindMask unknown, std::uint32_t parts,
                          std::vector<std::uint32_t>& stream) {
    if ((build | unknown) == 0) {
        return false;
    }
    DecodeStats& d = DECODE_STATS;
    if (Stress() && ++stress_count % 3 == 0) [[unlikely]] {
        unknown |= build;
        build = 0;
    }
    const bool timed = (d.emits.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    const LoweringSource source{maxwell3d.front_regs, program_table, program_names};
    if (new_chunk || !arena.Fits(AllBlocksBytes)) [[unlikely]] {
        NextChunk();
    }
    const std::size_t at = stream.size();
    // The longest entry. The header, the kinds (see MaskBits) and the changes are written last.
    stream.resize(at + 2 + ChangesWords + ChunkWords + NumBlockKinds * SentWords);
    std::uint32_t* const entry = stream.data() + at;
    std::uint32_t* next = entry + 2 + ChangesWords;
    const std::uint32_t chunk_bit = new_chunk ? NewChunkBit : 0;
    if (new_chunk) [[unlikely]] {
        BlockArena::Chunk* const chunk = arena.HandOver();
        std::memcpy(next, &chunk, sizeof(chunk));
        next += ChunkWords;
        new_chunk = false;
    }
    StateChanges changes{};
    std::uint32_t sent = 0;
    ForEachSlot(slots, [&]<typename Block>(Slot<Block>& slot, KindMask bit) {
        if ((build & bit) != 0) {
            std::uint32_t* const end = Send(slot, bit, source, parts, changes, next);
            sent |= end != next ? bit : 0;
            next = end;
        }
    });
    forced = static_cast<KindMask>((forced & ~sent) | unknown);
    // Built and unchanged: the GPU thread registers hold the block decode sent last
    const KindMask confirmed = static_cast<KindMask>(build & ~sent);
    entry[1] = sent | static_cast<std::uint32_t>(unknown) << MaskBits |
               static_cast<std::uint32_t>(confirmed) << (2 * MaskBits) | chunk_bit;
    std::memcpy(entry + 2, &changes, sizeof(changes));
    const std::size_t words = static_cast<std::size_t>(next - entry);
    entry[0] = StreamKindBlocks | static_cast<std::uint32_t>((words - 1) << 8);
    stream.resize(at + words);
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
    ForEachSlot(slots, []<typename Block>(Slot<Block>& slot, KindMask) { slot.id = 0; });
    forced = 0;
    // An entry that names the current chunk may never be read
    new_chunk = true;
}

BlockIds::BlockIds() {
    static std::atomic<BlockId> instances{0};
    base = (BlockId{1} + (instances.fetch_add(1, std::memory_order_relaxed) % 0x7FFF)) << 48;
}

MaxwellFrontend::MaxwellFrontend(Tegra::Engines::Maxwell3D& maxwell3d_) : maxwell3d{maxwell3d_} {
    LOG_INFO(HW_GPU, "GPU IR: build{}{}{}", GetMode() == Mode::Verify ? " and verify" : "",
             UseBlocks() ? ", the backend takes state from the blocks" : "",
             Stress() ? ", stress test of the rare paths" : "");
    draw_blocks.program_table = &program_table;
}

void MaxwellFrontend::Reset() {
    draw_blocks.command.blocks = {};
    rebuild = AllKinds;
    draw_ready = false;
    index_range_known = false;
    verified_blocks.reset();
}

template <typename Block>
const Block*& MaxwellFrontend::Current() {
    return draw_blocks.*std::get<const Block * DrawBlocks::*>(DRAW_BLOCKS);
}

template <typename Block>
void MaxwellFrontend::Reserve() {
    if (arena.Fits<Block>()) [[likely]] {
        return;
    }
    // The current blocks of this arena follow: the blocks of a draw are in its last chunk or in
    // the one of the decode side
    arena.NextChunk();
    ForEachKind([this]<typename Other>(std::size_t kind) {
        const Other*& other = Current<Other>();
        if ((CurrentId(kind) & ExecuteBuiltId) != 0) {
            other = arena.Place(*other);
        }
    });
}

template <typename Block>
void MaxwellFrontend::Replace(std::size_t kind, BlockId id, const Block* block,
                              const StateChanges* known) {
    BlockId& current_id = CurrentId(kind);
    const Block*& current = Current<Block>();
    if (known != nullptr) {
        changes.Add(known->Only(static_cast<BlockKind>(kind)));
    } else {
        changes.Add(current_id != 0 ? ChangesBetween(*current, *block)
                                    : AllChanges(static_cast<BlockKind>(kind)));
    }
    current = block;
    current_id = id;
}

void MaxwellFrontend::Apply(const std::uint32_t* words, [[maybe_unused]] std::uint32_t count) {
    Stats& s = STATS;
    const bool timed = (s.applies.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    const KindMask sent = static_cast<KindMask>(words[0] & AllKinds);
    const KindMask unknown = static_cast<KindMask>((words[0] >> MaskBits) & AllKinds);
    const KindMask confirmed = static_cast<KindMask>((words[0] >> (2 * MaskBits)) & AllKinds);
    StateChanges sent_changes;
    std::memcpy(&sent_changes, words + 1, sizeof(sent_changes));
    const std::uint32_t* next = words + 1 + ChangesWords;
    if ((words[0] & NewChunkBit) != 0) [[unlikely]] {
        std::memcpy(&decode_chunk, next, sizeof(decode_chunk));
        next += ChunkWords;
        // The blocks decode sent last are at the start of the new chunk, under the same ids
        ForEachKind([this]<typename Block>(std::size_t kind) {
            if (FromDecode(kind)) {
                Current<Block>() = BlockArena::At<Block>(decode_chunk, CHUNK_START[kind]);
            }
        });
        decode_lease = BlockArena::TakeOver(decode_chunk);
    }
    // A decode block holds what this side's registers hold here, HLE writes included: decode
    // marks the kinds an HLE macro changes, or sends them as unknown
    KindMask known = sent;
    ForEachKind([&]<typename Block>(std::size_t kind) {
        const KindMask bit = KindBit(static_cast<BlockKind>(kind));
        if (((sent | confirmed) & bit) == 0) {
            return;
        }
        // Does this side hold the block decode sent last, or one it built?
        const bool from_decode = FromDecode(kind);
        if ((sent & bit) == 0) {
            known |= from_decode ? bit : KindMask{0};
            return;
        }
        BlockId id;
        std::memcpy(&id, next, sizeof(id));
        const std::uint32_t offset = next[2];
        next += SentWords;
        // Decode compared it with the block it sent before
        Replace(kind, id, BlockArena::At<Block>(decode_chunk, offset),
                from_decode ? &sent_changes : nullptr);
    });
    rebuild = static_cast<KindMask>((rebuild & ~known) | unknown);
    s.applies.Add();
    if (timed) {
        s.apply_time.samples.Add();
        s.apply_time.nanoseconds.Add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
}

template <typename Block>
void MaxwellFrontend::Refresh(std::size_t kind, const LoweringSource& source) {
    Block block;
    std::memset(&block, 0, sizeof(block));
    Lower(source, block);
    Stats& s = STATS;
    const bool same =
        CurrentId(kind) != 0 && std::memcmp(&block, Current<Block>(), sizeof(Block)) == 0;
    if ((rebuild & KindBit(static_cast<BlockKind>(kind))) != 0) {
        s.built[kind].Add();
    } else if (!same) {
        s.mismatches[kind].Add();
    }
    if (!same) {
        Reserve<Block>();
        Replace(kind, ExecuteBuiltId | id_source.Next(), arena.Place(block), nullptr);
    }
}

void MaxwellFrontend::Update() {
    const bool verify = GetMode() == Mode::Verify;
    if (rebuild == 0 && !verify) [[likely]] {
        return;
    }
    const LoweringSource source{maxwell3d.regs, program_table, program_names};
    ForEachKind([&]<typename Block>(std::size_t kind) {
        if (verify || (rebuild & KindBit(static_cast<BlockKind>(kind))) != 0) {
            Refresh<Block>(kind, source);
        }
    });
    rebuild = 0;
    if (verify) {
        VerifyChanges();
    }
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

void MaxwellFrontend::Sync() {
    index_range_known = false;
    changes.Add(StateGroup::IndexBuffer);
    Update();
}

void MaxwellFrontend::OnDirectDraw(bool indexed, std::uint32_t instance_count) {
    Stats& s = STATS;
    const bool timed = (s.draws.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    if (Stress() && ++stress_count % 5 == 0) [[unlikely]] {
        rebuild = AllKinds;
    }

    Update();
    SetArgs(indexed, instance_count);

    ++s.frame_commands;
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
    Sync();
    STATS.legacy_draws.Add();
}

void MaxwellFrontend::SetArgs(bool indexed, std::uint32_t instance_count) {
    const Tegra::Engines::DrawManager::State& draw = maxwell3d.draw_manager->GetDrawState();
    DrawArgs& args = draw_blocks.command.args;
    args.topology = ToTopology(draw.topology);
    args.indexed = indexed ? 1 : 0;
    args.base_instance = draw.base_instance;
    args.instance_count = instance_count;
    args.host_draw_parameters =
        maxwell3d.engine_state == Maxwell3D::EngineHint::OnHLEMacro ? 1 : 0;
    if (!indexed) {
        index_range_known = false;
        args.index_address = 0;
        args.index_limit = 0;
        args.index_format = IndexFormat::U8;
        args.first = draw.vertex_buffer.first;
        args.count = draw.vertex_buffer.count;
        args.base_vertex = 0;
        return;
    }
    const GpuAddress address = draw.index_buffer.StartAddress();
    const GpuAddress limit = draw.index_buffer.EndAddress();
    const IndexFormat format = ToIndexFormat(draw.index_buffer.format);
    const bool same = index_range_known && args.index_address == address &&
                      args.index_limit == limit && args.index_format == format &&
                      args.first == draw.index_buffer.first &&
                      args.count == draw.index_buffer.count;
    changes.AddIf(!same, StateGroup::IndexBuffer);
    index_range_known = true;
    args.index_address = address;
    args.index_limit = limit;
    args.index_format = format;
    args.first = draw.index_buffer.first;
    args.count = draw.index_buffer.count;
    args.base_vertex = static_cast<std::int32_t>(draw.base_index);
}

} // namespace VideoCommon::IR
