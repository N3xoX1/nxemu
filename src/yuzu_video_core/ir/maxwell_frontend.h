// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Maxwell frontend of the GPU IR: direct draws become IR draw commands, and the backend takes
// their state from the blocks instead of the Maxwell registers. The other draws, clears and the
// backends without TakesIrBlocks() read the registers.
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
// To look for a bug, NXEMU_GPU_IR=0 has every draw read the registers. NXEMU_GPU_IR=verify also
// rebuilds every block from the GPU thread registers on every draw, computes the backend state
// from the registers too, and counts the differences.

#include <array>
#include <cstdint>
#include <memory>
#include <tuple>
#include <utility>

#include "yuzu_video_core/ir/block_delta.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace Tegra::Engines {
class Maxwell3D;
class WordStream;
}

namespace VideoCommon::IR {

enum class Mode : std::uint8_t {
    Off,    ///< direct draws read the Maxwell registers
    On,     ///< the backend takes the state of direct draws from the blocks
    Verify, ///< the backend also computes it from the registers, and differences are counted
};

/// Read when the module loads
namespace Options {
extern const Mode MODE;
extern const bool STRESS;
} // namespace Options

/// From NXEMU_GPU_IR: on by default, 0 turns it off
inline Mode GetMode() {
    return Options::MODE;
}

/// For backends that can: they take state from the blocks
inline bool UseBlocks() {
    return Options::MODE != Mode::Off;
}

/// Test mode (env NXEMU_GPU_IR_STRESS=1): decode sends every third emit as unknown and the GPU
/// thread rebuilds every block on every fifth draw, so the paths games rarely take run often
inline bool Stress() {
    return Options::STRESS;
}

/// The backend computed state from a block that differs from the old path, for verify
void ReportBackendMismatch(BlockKind kind);

/// Blocks of the direct draw the backend is about to record. They are copies of the GPU thread,
/// which no other thread writes, and stay the same until the next draw.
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

/// Bit of RegisterUses() set on the methods that may draw
constexpr KindMask DrawMethodBit = 0x8000;

/// Bit of RegisterUses() set on methods that may flush a queued deferred instanced draw
/// (ProcessQueryCondition -> DrawDeferred)
constexpr KindMask DeferredFlushBit = 0x4000;

/// Bit of RegisterUses() set on the methods that use the state without a draw call of the guest
/// geometry: clears (they can also flush a deferred draw) and texture draws
constexpr KindMask StateUseBit = 0x2000;
static_assert((AllKinds & (DrawMethodBit | DeferredFlushBit | StateUseBit)) == 0);

/// Per Maxwell3D register: the KindMask of the blocks that read it, plus DrawMethodBit /
/// DeferredFlushBit / StateUseBit
const RegisterUse* RegisterUses();
/// The same for the decode thread. All zero when not active, so it marks nothing.
RegisterUseTable DecodeRegisterUses(bool active);


/// Kind of the Maxwell3D method stream entry that carries blocks
constexpr std::uint32_t StreamKindBlocks = 8;

/// Decode thread side
class DecodeFrontend {
public:
    /// The table must outlive the decode side, which only names programs in it
    explicit DecodeFrontend(ProgramTable& program_table_) : program_table{program_table_} {}

    /// Appends a StreamKindBlocks entry to the method stream. Kinds in `build` are rebuilt from
    /// the decode registers and sent when they changed; kinds in `unknown` have a register the
    /// decode side does not know: the GPU thread builds them itself. Returns false, with the
    /// stream unchanged, when there is nothing to send.
    /// `written` has the vertex buffers and attributes written since the last call.
    bool Emit(const Tegra::Engines::Maxwell3D& maxwell3d, KindMask build, KindMask unknown,
              RegisterUse written, Tegra::Engines::WordStream& stream);

    /// Drops cached block state so the next Emit sends fresh blocks (e.g. capture restore)
    void Reset();

private:
    /// Builds the block and writes its words when it is not the one sent last. Returns where the
    /// next words go.
    template <typename Block>
    std::uint32_t* Send(KindMask bit, const LoweringSource& source, RegisterUse written,
                        StateChanges& changes, std::uint32_t* words);

    ProgramTable& program_table;
    ProgramNames program_names;
    /// The blocks sent last
    BlockTypes blocks{};
    /// Kinds sent since the last Reset()
    KindMask valid = 0;
    /// Kinds sent as unknown: the parts written then are not known, their next build does all
    KindMask all_parts = 0;
    std::uint32_t stress_count = 0;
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

    /// The backend is about to use the current registers for something else than a direct draw:
    /// brings the blocks, so the changes TakeChanges() tells, up to date with them
    void Sync();

    bool HasChanges() const {
        return changes.groups != 0;
    }

    /// Backend: what changed since the last call, for the blocks and the index buffer
    StateChanges TakeChanges() {
        return std::exchange(changes, StateChanges{});
    }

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
    /// The current block of a kind. It is the one of draw_blocks, so a draw only has to add its
    /// arguments.
    template <typename Block>
    const Block*& Current();

    /// Makes the block the current one, and finds the changes by comparing it with the one it
    /// replaces
    template <typename Block>
    void Replace(std::size_t kind, const Block& block);

    /// Makes the block of this kind the one of the registers, when it may not be
    template <typename Block>
    void Refresh(std::size_t kind, const LoweringSource& source);

    /// Builds the blocks of the rebuild mask, all of them in verify mode
    void Update();

    /// Verify mode: the changes tell everything that differs from the last verified blocks
    void VerifyChanges();

    void SetArgs(bool indexed, std::uint32_t instance_count);

    Tegra::Engines::Maxwell3D& maxwell3d;
    ProgramTable program_table;
    ProgramNames program_names;
    /// The blocks decode sent last. They follow its registers: an entry tells all that changed.
    BlockTypes decode_blocks{};
    /// Blocks built here, from the registers of this side
    BlockTypes built_blocks{};
    /// Kinds whose current block is the one of decode_blocks
    KindMask from_decode = 0;
    /// Kinds to build from this side's registers at the next draw
    KindMask rebuild = AllKinds;
    DrawBlocks draw_blocks{};
    bool draw_ready = false;
    StateChanges changes{};
    /// The index range in draw_blocks is the one the backend was told about last
    bool index_range_known = false;
    /// Verify mode: the blocks at the last VerifyChanges()
    std::unique_ptr<BlockTypes> verified_blocks;
    BlockIds id_source;
    std::uint32_t stress_count = 0;
};

} // namespace VideoCommon::IR
