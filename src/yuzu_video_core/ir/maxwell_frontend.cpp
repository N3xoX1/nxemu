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

/// Word 1 of a StreamKindBlocks entry: the kinds sent, then the unknown and the confirmed ones
constexpr std::uint32_t MaskBits = 10;
static_assert(NumBlockKinds <= MaskBits);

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

std::array<KindMask, Maxwell::NUM_REGS> MakeRegisterKinds() {
    std::array<KindMask, Maxwell::NUM_REGS> table = LoweredRegisterKinds();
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

const KindMask* RegisterKinds() {
    static const std::array<KindMask, Maxwell::NUM_REGS> table =
        GetMode() == Mode::Off ? std::array<KindMask, Maxwell::NUM_REGS>{}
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

template <typename Block>
bool DecodeFrontend::Send(Slot<Block>& slot, KindMask bit, const LoweringSource& source,
                          std::vector<std::uint32_t>& stream) {
    Block block;
    std::memset(&block, 0, sizeof(block));
    Lower(source, block);
    if ((forced & bit) == 0 && slot.id != 0 &&
        std::memcmp(&block, &slot.block, sizeof(Block)) == 0) {
        return false;
    }
    std::memcpy(&slot.block, &block, sizeof(Block));
    slot.id = id_source.Next();
    stream.push_back(static_cast<std::uint32_t>(slot.id));
    stream.push_back(static_cast<std::uint32_t>(slot.id >> 32));
    AppendBlock(stream, block);
    GetDecodeStats().sent[KindIndex(bit)].Add();
    return true;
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
    const LoweringSource source{maxwell3d.front_regs, program_table, program_names};
    const std::size_t at = stream.size();
    stream.push_back(0); // header
    stream.push_back(0); // kinds, see MaskBits
    std::uint32_t sent = 0;
    ForEachSlot(slots, [&]<typename Block>(Slot<Block>& slot, KindMask bit) {
        if ((build & bit) != 0 && Send(slot, bit, source, stream)) {
            sent |= bit;
        }
    });
    forced = static_cast<KindMask>((forced & ~sent) | unknown);
    // Built and unchanged: the GPU thread registers hold the block decode sent last
    const KindMask confirmed = static_cast<KindMask>(build & ~sent);
    if (sent == 0 && unknown == 0 && confirmed == 0) {
        stream.resize(at);
        return false;
    }
    stream[at + 1] = sent | (static_cast<std::uint32_t>(unknown) << MaskBits) |
                     (static_cast<std::uint32_t>(confirmed) << (2 * MaskBits));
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
    ForEachSlot(slots, []<typename Block>(Slot<Block>& slot, KindMask) { slot.id = 0; });
    forced = 0;
}

BlockIds::BlockIds() {
    static std::atomic<BlockId> instances{0};
    base = (BlockId{1} + (instances.fetch_add(1, std::memory_order_relaxed) % 0x7FFF)) << 48;
}

MaxwellFrontend::MaxwellFrontend(Tegra::Engines::Maxwell3D& maxwell3d_) : maxwell3d{maxwell3d_} {}

void MaxwellFrontend::Reset() {
    ForEachSlot(slots, []<typename Block>(Slot<Block>& slot, KindMask) { slot.id = 0; });
    rebuild = AllKinds;
    draw_ready = false;
}

template <typename Block>
void MaxwellFrontend::Store(Slot<Block>& slot, BlockId id, const void* bytes) {
    if (!arena.Fits<Block>()) [[unlikely]] {
        // The other current blocks follow: the blocks of a draw are always in one chunk
        arena.NextChunk();
        ForEachSlot(slots, [this]<typename Other>(Slot<Other>& other, KindMask) {
            if (other.block != nullptr) {
                other.block = arena.Place<Other>(other.block);
            }
        });
    }
    slot.block = arena.Place<Block>(bytes);
    slot.id = id;
}

void MaxwellFrontend::Apply(const std::uint32_t* words, [[maybe_unused]] std::uint32_t count) {
    Stats& s = GetStats();
    const bool timed = (s.applies.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    const KindMask sent = static_cast<KindMask>(words[0] & AllKinds);
    const KindMask unknown = static_cast<KindMask>((words[0] >> MaskBits) & AllKinds);
    const KindMask confirmed = static_cast<KindMask>((words[0] >> (2 * MaskBits)) & AllKinds);
    const std::uint32_t* next = words + 1;
    // A decode block holds what this side's registers hold here, HLE writes included: decode
    // marks the kinds an HLE macro changes, or sends them as unknown
    KindMask known = sent;
    ForEachSlot(slots, [&]<typename Block>(Slot<Block>& slot, KindMask bit) {
        if ((sent & bit) != 0) {
            BlockId id;
            std::memcpy(&id, next, sizeof(id));
            Store(slot, id, next + 2);
            next += 2 + sizeof(Block) / 4;
        } else if ((confirmed & bit) != 0 && slot.id != 0 && (slot.id & ExecuteBuiltId) == 0) {
            // A confirmed kind is the decode block this side holds, unless it built its own
            known |= bit;
        }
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
void MaxwellFrontend::Refresh(Slot<Block>& slot, KindMask bit, const LoweringSource& source) {
    Block block;
    std::memset(&block, 0, sizeof(block));
    Lower(source, block);
    Stats& s = GetStats();
    const bool same = slot.id != 0 && std::memcmp(&block, slot.block, sizeof(Block)) == 0;
    if ((rebuild & bit) != 0) {
        s.built[KindIndex(bit)].Add();
    } else if (!same) {
        s.mismatches[KindIndex(bit)].Add();
    }
    if (!same) {
        Store(slot, ExecuteBuiltId | id_source.Next(), &block);
    }
}

void MaxwellFrontend::OnDirectDraw(bool indexed, std::uint32_t instance_count) {
    Stats& s = GetStats();
    const bool timed = (s.draws.Get() & TIMED_MASK) == 0;
    const Clock::time_point start = timed ? Clock::now() : Clock::time_point{};
    if (Stress() && ++stress_count % 5 == 0) [[unlikely]] {
        rebuild = AllKinds;
    }

    const bool verify = GetMode() == Mode::Verify;
    if (rebuild != 0 || verify) [[unlikely]] {
        const LoweringSource source{maxwell3d.regs, program_table, program_names};
        ForEachSlot(slots, [&]<typename Block>(Slot<Block>& slot, KindMask bit) {
            if (verify || (rebuild & bit) != 0) {
                Refresh(slot, bit, source);
            }
        });
        rebuild = 0;
    }
    std::apply(
        [this](const auto&... slot) {
            draw_blocks = DrawBlocks{slot.block..., &program_table,
                                     DrawCommand{{slot.id...}, DrawArgs{}}};
        },
        slots);
    draw_blocks.command.args = BuildArgs(indexed, instance_count);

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
    args.host_draw_parameters =
        maxwell3d.engine_state == Maxwell3D::EngineHint::OnHLEMacro ? 1 : 0;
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
