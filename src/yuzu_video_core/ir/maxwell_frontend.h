// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Maxwell frontend of the GPU IR: draws become IR draw commands, and the backends take their
// state from the blocks instead of the Maxwell registers, as clears and texture draws do for the
// state they share with draws.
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
// NXEMU_GPU_IR=verify compares all this with the registers on every draw, see draw_blocks.h.

#include <array>
#include <cstdint>
#include <memory>
#include <tuple>
#include <utility>

#include "yuzu_video_core/engines/draw_manager.h"
#include "yuzu_video_core/ir/block_delta.h"
#include "yuzu_video_core/ir/draw_blocks.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace Tegra::Engines {
class WordStream;
}

namespace VideoCommon::IR {

namespace Options {
extern const bool STRESS;
} // namespace Options

/// Test mode (env NXEMU_GPU_IR_STRESS=1): decode sends every third emit as unknown and the GPU
/// thread rebuilds every block on every fifth draw, so the paths games rarely take run often
inline bool Stress() {
    return Options::STRESS;
}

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
static_assert((AllKinds & (DrawMethodBit | DeferredFlushBit | StateUseBit | IrOnlyBit)) == 0);

/// Per Maxwell3D register: the KindMask of the blocks that read it, plus DrawMethodBit /
/// DeferredFlushBit / StateUseBit
const RegisterUse* RegisterUses();
/// The same for the decode thread
RegisterUseTable DecodeRegisterUses();

/// Kind of the Maxwell3D method stream entry that carries blocks
constexpr std::uint32_t StreamKindBlocks = 8;

/// Decode thread side
class DecodeFrontend {
public:
    /// The table must outlive the decode side, which only names programs in it
    explicit DecodeFrontend(ProgramTable& program_table_) : program_table{program_table_} {}

    /// Appends a StreamKindBlocks entry to the method stream. Kinds in `build` are rebuilt from
    /// the decode registers and sent when they changed (unchanged ones are marked confirmed so
    /// the GPU thread knows decode holds them); kinds in `unknown` have a register the decode
    /// side does not know, so the GPU thread builds them itself. Returns false, with the stream
    /// unchanged, when both `build` and `unknown` are zero.
    /// `written` has the vertex buffers and attributes written since the last call.
    bool Emit(const MaxwellRegs& regs, KindMask build, KindMask unknown, RegisterUse written,
              Tegra::Engines::WordStream& stream);

    /// Drops cached block state so the next Emit sends fresh blocks (e.g. capture restore)
    void Reset();

private:
    /// Builds the block and writes its words when it is not the one sent last. Returns where the
    /// next words go.
    template <typename Block>
    std::uint32_t* Send(KindMask bit, const LoweringSource& source, RegisterUse written,
                        StateChanges& changes, std::uint32_t* words);
    std::uint32_t* SendKind(std::size_t kind, const LoweringSource& source, RegisterUse written,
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
    explicit MaxwellFrontend(const MaxwellRegs& regs);

    /// A StreamKindBlocks entry from the decode side
    void Apply(const std::uint32_t* words, std::uint32_t count);

    /// Drops cached block state and forces rebuild from registers (e.g. capture restore)
    void Reset();

    /// An HLE macro on this side wrote registers of these kinds
    void MarkWritten(KindMask kinds) {
        rebuild |= kinds;
    }

    /// A draw is about to run with the current registers
    void OnDraw(const Tegra::Engines::DrawManager::State& draw, bool host_draw_parameters,
                bool indexed, std::uint32_t instance_count);

    /// The same for a draw the GPU reads the arguments of from a buffer
    void OnIndirectDraw(const Tegra::Engines::DrawManager::State& draw, bool host_draw_parameters,
                        bool indexed);

    /// The backend is about to use the current state without a draw: brings the blocks, so the
    /// changes TakeChanges() tells, up to date with the registers
    void Update();
    /// Updates state blocks and lowers the clear command for a Clear call
    [[nodiscard]] ClearCommand OnClear(std::uint32_t layers);

    bool HasChanges() const {
        return changes.groups != 0;
    }

    /// Backend: what changed since the last call, for the blocks and the index buffer
    StateChanges TakeChanges() {
        return std::exchange(changes, StateChanges{});
    }

    /// Backend: the current state, with the arguments of the last draw. It stays at the same
    /// place for the life of the frontend.
    const DrawBlocks& Blocks() const {
        return draw_blocks;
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
    void RefreshKind(std::size_t kind, const LoweringSource& source);
    const std::uint32_t* ApplyKind(std::size_t kind, KindMask sent, const StateChanges& sent_changes,
                                   bool merge_changes_here, const std::uint32_t* next);

    /// Verify mode: the changes tell everything that differs from the last verified blocks
    void VerifyChanges();

    void BeginDraw();
    /// The arguments every draw has, then the ones of an indexed draw
    DrawArgs& SetArgs(const Tegra::Engines::DrawManager::State& draw, bool host_draw_parameters,
                      bool indexed, std::uint32_t instance_count);
    void SetIndexArgs(const Tegra::Engines::DrawManager::State& draw);

    const MaxwellRegs& regs;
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
    StateChanges changes{};
    /// The index range in draw_blocks is the one the backend was told about last
    bool index_range_known = false;
    /// Verify mode: the blocks at the last VerifyChanges()
    std::unique_ptr<BlockTypes> verified_blocks;
    BlockIds id_source;
    std::uint32_t stress_count = 0;
};

} // namespace VideoCommon::IR
