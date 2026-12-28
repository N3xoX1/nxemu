// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Maxwell frontend of the GPU IR: draws become IR draw commands, and the backends take their
// state from the blocks instead of the Maxwell registers, as clears and texture draws do for the
// state they share with draws.
//
// The state blocks are built on the decode thread, from the registers. A register write marks
// the kinds of block that read it; before a draw or a clear, the decode side rebuilds the marked
// kinds and queues the changed blocks in the Maxwell3D command stream. The GPU thread copies them
// when it runs the stream, so a draw only reads ready blocks and commands: the GPU thread has no
// registers, but in verify mode.
//
// NXEMU_GPU_IR=verify compares all this with the registers on every draw, see draw_blocks.h.

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <tuple>
#include <utility>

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

/// Called once per presented frame on the GPU thread: reports and clears the frame's stream
void OnFrame();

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
};

/// GPU thread side
class MaxwellFrontend {
public:
    /// The registers are only read in verify mode
    explicit MaxwellFrontend(const MaxwellRegs& regs);

    /// A StreamKindBlocks entry from the decode side
    void Apply(const std::uint32_t* words, std::uint32_t count);

    /// Forgets the blocks, decode sends all of them again (e.g. capture restore)
    void Reset();

    /// A draw is about to run with the current blocks
    void OnDraw(const DrawArgs& args, std::span<const std::uint8_t> inline_indices = {});

    /// The same for a draw the GPU reads the arguments of from a buffer
    void OnIndirectDraw(const DrawArgs& args, const IndirectArgs& indirect);

    /// The draw returned: its inline indices go away
    void OnDrawEnd() {
        draw_blocks.command.inline_indices = {};
    }

    /// The backend is about to use the current state without a draw: verify mode checks it
    void Update();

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
    const std::uint32_t* ApplyKind(std::size_t kind, const std::uint32_t* next);

    /// Verify mode: the blocks are the ones of the registers, and the changes tell everything that
    /// differs from the last verified ones
    void Verify();

    const MaxwellRegs& regs;
    ProgramTable program_table;
    /// The blocks decode sent last, draw_blocks points to them
    BlockTypes blocks{};
    DrawBlocks draw_blocks{};
    StateChanges changes{};
    /// The index range in draw_blocks is the one the backend was told about last
    bool index_range_known = false;
    struct Verified {
        BlockTypes blocks{}; ///< at the last Verify()
        ProgramNames program_names;
    };
    std::unique_ptr<Verified> verified;
    BlockIds id_source;
};

} // namespace VideoCommon::IR
