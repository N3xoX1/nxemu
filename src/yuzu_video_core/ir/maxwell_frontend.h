// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Maxwell frontend of the GPU IR: turns the registers into blocks, see graphics_state.h for what
// the GPU thread does with them.
//
// The state blocks are built on the decode thread, from the registers. A register write marks
// the kinds of block that read it; before a draw or a clear, the decode side rebuilds the marked
// kinds and queues the changed blocks in the Maxwell3D command stream. The GPU thread copies them
// when it runs the stream, so a draw only reads ready blocks and commands: the GPU thread has no
// registers, but in verify mode.
//
// NXEMU_GPU_IR=verify compares all this with the registers on every draw, see draw_blocks.h.

#include <cstdint>

#include "yuzu_video_core/ir/block_sender.h"
#include "yuzu_video_core/ir/ir_types.h"
#include "yuzu_video_core/ir/maxwell_lowering.h"
#include "yuzu_video_core/ir/program_table.h"
#include "yuzu_video_core/ir/state_changes.h"

namespace Tegra::Engines {
class WordStream;
}

namespace VideoCommon::IR {

class GraphicsState;

/// The RegisterUse of each Maxwell3D register
RegisterUseTable DecodeRegisterUses();

/// Kind of the Maxwell3D method stream entry that carries blocks
constexpr std::uint32_t StreamKindBlocks = 8;

/// Decode thread side
class DecodeFrontend {
public:
    /// The table must outlive the decode side, which only names programs in it
    explicit DecodeFrontend(ProgramTable& program_table_) : program_table{program_table_} {}

    /// Appends a StreamKindBlocks entry to the method stream: the kinds of `build` that changed,
    /// rebuilt from the decode registers. Returns false, with the stream unchanged, when none did.
    /// `written` has the vertex buffers and attributes written since the last call.
    bool Emit(const MaxwellRegs& regs, KindMask build, RegisterUse written,
              Tegra::Engines::WordStream& stream);

    /// Drops cached block state so the next Emit sends fresh blocks (e.g. capture restore)
    void Reset() {
        sender.Reset();
    }

private:
    ProgramTable& program_table;
    ProgramNames program_names;
    BlockSender sender;
};

/// Verify mode: checks the state against the registers from now on. They must outlive it.
void CheckAgainstRegisters(GraphicsState& state, const MaxwellRegs& regs);

/// Verify mode: the registers the state comes from, for the checks of a backend. Null outside of
/// it, or when another frontend made the state.
const MaxwellRegs* RegistersOf(const GraphicsState& state);

} // namespace VideoCommon::IR
