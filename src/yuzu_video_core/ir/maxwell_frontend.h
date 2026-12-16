// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Maxwell frontend of the GPU IR, step 2: direct draws become IR draw commands. The legacy
// rasterizer still draws; the IR is built beside it so its cost and its blocks can be measured
// and checked.
//
// The state blocks are built on the decode thread, from the decode side registers. A register
// write marks the kinds of block that read it; before a method that may draw, the decode side
// rebuilds the marked kinds and queues the changed blocks in the Maxwell3D method stream. The
// GPU thread copies them when it runs the stream, so a draw only reads ready blocks.
//
// The GPU thread builds a kind itself only after an HLE macro wrote one of its registers there,
// or while the decode side does not know one (a stale register): it builds it once from its own
// registers and goes back to the decode blocks.
//
// NXEMU_GPU_IR=1 builds the IR, NXEMU_GPU_IR=verify also rebuilds every block from the GPU
// thread registers on every draw and counts blocks that differ. Unset, nothing is built.
//
// NXEMU_GPU_IR_USE=1 has the backend take the state it has moved to the IR from the blocks of
// the draw instead of the Maxwell registers (step 3). With verify, the backend also computes
// that state the old way and counts differences.

#include <array>
#include <cstdint>
#include <tuple>
#include <utility>
#include <vector>

#include "yuzu_video_core/ir/block_arena.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/program_table.h"

namespace Tegra::Engines {
class Maxwell3D;
}

namespace VideoCommon::IR {

enum class Mode : std::uint8_t {
    Off,
    Build,
    Verify,
};

/// Read once from NXEMU_GPU_IR
Mode GetMode();

/// Read once from NXEMU_GPU_IR_USE: the backend takes state from the blocks
bool UseBlocks();

/// Test mode (env NXEMU_GPU_IR_STRESS=1): decode sends every third emit as unknown and the GPU
/// thread rebuilds every block on every fifth draw, so the paths games rarely take run often
bool Stress();

/// The backend computed state from a block that differs from the old path, for verify
void ReportBackendMismatch(BlockKind kind);

/// Blocks of the direct draw the backend is about to record. Blocks never change once they are
/// here: they stay readable as long as the arena of the frontend says (see block_arena.h).
/// An unchanged id in the command is an unchanged block.
struct DrawBlocks {
    const TargetsBlock* targets;
    const ViewportsBlock* viewports;
    const VertexBuffersBlock* vertex_buffers;
    const ProgramsBlock* programs;
    const RasterBlock* raster;
    const DepthStencilBlock* depth_stencil;
    const BlendBlock* blend;
    const VertexInputBlock* vertex_input;
    const ResourceTablesBlock* resource_tables;
    const ProgramTable* program_table; ///< names the programs of the programs block
    DrawCommand command;
};

/// Called once per presented frame on the GPU thread: reports and clears the frame's stream
void OnFrame();

/// Bit of RegisterKinds() set on the methods that may draw
constexpr KindMask DrawMethodBit = 0x8000;

/// Bit of RegisterKinds() set on methods that may flush a queued deferred instanced draw
/// (ProcessQueryCondition / ShouldExecuteClear -> DrawDeferred)
constexpr KindMask DeferredFlushBit = 0x4000;
static_assert((AllKinds & (DrawMethodBit | DeferredFlushBit)) == 0);

/// Per Maxwell3D register: the KindMask of the blocks that read it, plus DrawMethodBit /
/// DeferredFlushBit. All zero when the IR is off, so the decode side marks nothing.
const KindMask* RegisterKinds();

/// Kind of the Maxwell3D method stream entry that carries blocks
constexpr std::uint32_t StreamKindBlocks = 8;

/// One Slot<Block> for each kind of block, in BlockKind order
template <template <typename> typename Slot, typename Types>
struct SlotsOf;
template <template <typename> typename Slot, typename... Blocks>
struct SlotsOf<Slot, std::tuple<Blocks...>> {
    using Type = std::tuple<Slot<Blocks>...>;
};

/// Decode thread side
class DecodeFrontend {
public:
    /// The table must outlive the decode side, which only names programs in it
    explicit DecodeFrontend(ProgramTable& program_table_) : program_table{program_table_} {}

    /// Appends a StreamKindBlocks entry to the method stream. Kinds in `build` are rebuilt from
    /// the decode registers and sent when they changed; kinds in `unknown` have a register the
    /// decode side does not know: the GPU thread builds them itself. Returns false, with the
    /// stream unchanged, when there is nothing to send.
    bool Emit(const Tegra::Engines::Maxwell3D& maxwell3d, KindMask build, KindMask unknown,
              std::vector<std::uint32_t>& stream);

    /// Drops cached block state so the next Emit sends fresh blocks (e.g. capture restore)
    void Reset();

private:
    /// The block sent last
    template <typename Block>
    struct Slot {
        Block block{};
        BlockId id = 0;
    };

    /// Builds the block and appends it to the stream when it is not the one sent last
    template <typename Block>
    bool Send(Slot<Block>& slot, KindMask bit, const LoweringSource& source,
              std::vector<std::uint32_t>& stream);

    ProgramTable& program_table;
    ProgramNames program_names;
    SlotsOf<Slot, BlockTypes>::Type slots;
    BlockIds id_source;
    std::uint32_t stress_count = 0;
    /// Kinds sent as unknown: their next build is sent even when it matches the slot, the GPU
    /// thread may hold another block for them
    KindMask forced = 0;
};

/// GPU thread side
class MaxwellFrontend {
public:
    explicit MaxwellFrontend(Tegra::Engines::Maxwell3D& maxwell3d);

    /// A StreamKindBlocks entry from the decode side
    void Apply(const std::uint32_t* words, std::uint32_t count);

    /// Drops cached block state and forces rebuild from registers (e.g. capture restore)
    void Reset();

    /// An HLE macro on this side wrote registers of these kinds
    void MarkWritten(KindMask kinds) {
        rebuild |= kinds;
    }

    /// A direct draw is about to run with the current registers
    void OnDirectDraw(bool indexed, std::uint32_t instance_count);

    /// A draw the IR does not describe yet: it runs on the legacy path only
    void OnLegacyDraw();

    /// Backend: the blocks of the draw OnDirectDraw described, once; null after OnLegacyDraw.
    /// They stay there until the next draw.
    const DrawBlocks* TakeDraw() {
        return std::exchange(draw_ready, false) ? &draw_blocks : nullptr;
    }

    /// Programs of this channel, the decode side names them in the same table
    ProgramTable& Programs() {
        return program_table;
    }

private:
    /// The current block, in the arena
    template <typename Block>
    struct Slot {
        const Block* block = nullptr;
        BlockId id = 0;
    };

    /// Makes the block of this kind the one of the registers, when it may not be
    template <typename Block>
    void Refresh(Slot<Block>& slot, KindMask bit, const LoweringSource& source);

    /// Makes a copy of these bytes the current block
    template <typename Block>
    void Store(Slot<Block>& slot, BlockId id, const void* bytes);

    DrawArgs BuildArgs(bool indexed, std::uint32_t instance_count) const;

    Tegra::Engines::Maxwell3D& maxwell3d;
    ProgramTable program_table;
    ProgramNames program_names;
    BlockArena arena;
    SlotsOf<Slot, BlockTypes>::Type slots;
    /// Kinds to build from this side's registers at the next draw
    KindMask rebuild = AllKinds;
    DrawBlocks draw_blocks{};
    bool draw_ready = false;
    BlockIds id_source;
    std::uint32_t stress_count = 0;
};

} // namespace VideoCommon::IR
