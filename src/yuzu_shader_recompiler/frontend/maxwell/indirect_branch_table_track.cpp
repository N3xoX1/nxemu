// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>

#include <cstdint>
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/decode.h"
#include "yuzu_shader_recompiler/frontend/maxwell/indirect_branch_table_track.h"
#include "yuzu_shader_recompiler/frontend/maxwell/opcodes.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/load_constant.h"

namespace Shader::Maxwell {
namespace {
union Encoding {
    uint64_t raw;
    BitField<0, 8, IR::Reg> dest_reg;
    BitField<8, 8, IR::Reg> src_reg;
    BitField<20, 19, uint64_t> immediate;
    BitField<56, 1, uint64_t> is_negative;
    BitField<20, 24, int64_t> brx_offset;
};

// A walk back from a BRX towards the program's start. Stepping back from the lowest location (8)
// wraps the offset to the top of the address space, which still compares above the start, so the
// walk ends once it has read the start instead of comparing locations.
struct BackwardWalk {
    Location pos;
    bool done{};
};

template <typename Callable>
std::optional<uint64_t> Track(Environment& env, Location block_begin, BackwardWalk& walk,
                         Callable&& func) {
    while (!walk.done && walk.pos >= block_begin) {
        const Location read{walk.pos};
        const uint64_t insn{env.ReadInstruction(read.Offset())};
        walk.done = read == block_begin;
        --walk.pos;
        if (func(insn, Decode(insn))) {
            return insn;
        }
    }
    return std::nullopt;
}

std::optional<uint64_t> TrackLDC(Environment& env, Location block_begin, BackwardWalk& pos,
                            IR::Reg brx_reg) {
    return Track(env, block_begin, pos, [brx_reg](uint64_t insn, Opcode opcode) {
        const LDC::Encoding ldc{insn};
        return opcode == Opcode::LDC && ldc.dest_reg == brx_reg && ldc.size == LDC::Size::B32 &&
               ldc.mode == LDC::Mode::Default;
    });
}

std::optional<uint64_t> TrackSHL(Environment& env, Location block_begin, BackwardWalk& pos,
                            IR::Reg ldc_reg) {
    return Track(env, block_begin, pos, [ldc_reg](uint64_t insn, Opcode opcode) {
        const Encoding shl{insn};
        return opcode == Opcode::SHL_imm && shl.dest_reg == ldc_reg;
    });
}

std::optional<uint64_t> TrackIMNMX(Environment& env, Location block_begin, BackwardWalk& pos,
                              IR::Reg shl_reg) {
    return Track(env, block_begin, pos, [shl_reg](uint64_t insn, Opcode opcode) {
        const Encoding imnmx{insn};
        return opcode == Opcode::IMNMX_imm && imnmx.dest_reg == shl_reg;
    });
}
} // Anonymous namespace

std::optional<IndirectBranchTableInfo> TrackIndirectBranchTable(Environment& env, Location brx_pos,
                                                                Location block_begin) {
    const uint64_t brx_insn{env.ReadInstruction(brx_pos.Offset())};
    const Opcode brx_opcode{Decode(brx_insn)};
    if (brx_opcode != Opcode::BRX && brx_opcode != Opcode::JMX) {
        throw LogicError("Tracked instruction is not BRX or JMX");
    }
    const IR::Reg brx_reg{Encoding{brx_insn}.src_reg};
    const int32_t brx_offset{static_cast<int32_t>(Encoding{brx_insn}.brx_offset)};

    BackwardWalk pos{brx_pos};
    const std::optional<uint64_t> ldc_insn{TrackLDC(env, block_begin, pos, brx_reg)};
    if (!ldc_insn) {
        return std::nullopt;
    }
    const LDC::Encoding ldc{*ldc_insn};
    const uint32_t cbuf_index{static_cast<uint32_t>(ldc.index)};
    const uint32_t cbuf_offset{static_cast<uint32_t>(static_cast<int32_t>(ldc.offset.Value()))};
    const IR::Reg ldc_reg{ldc.src_reg};

    const std::optional<uint64_t> shl_insn{TrackSHL(env, block_begin, pos, ldc_reg)};
    if (!shl_insn) {
        return std::nullopt;
    }
    const Encoding shl{*shl_insn};
    const IR::Reg shl_reg{shl.src_reg};

    const std::optional<uint64_t> imnmx_insn{TrackIMNMX(env, block_begin, pos, shl_reg)};
    if (!imnmx_insn) {
        return std::nullopt;
    }
    const Encoding imnmx{*imnmx_insn};
    if (imnmx.is_negative != 0) {
        return std::nullopt;
    }
    const uint32_t imnmx_immediate{static_cast<uint32_t>(imnmx.immediate.Value())};
    return IndirectBranchTableInfo{
        .cbuf_index = cbuf_index,
        .cbuf_offset = cbuf_offset,
        .num_entries = imnmx_immediate + 1,
        .branch_offset = brx_offset,
        .branch_reg = brx_reg,
    };
}

} // namespace Shader::Maxwell
