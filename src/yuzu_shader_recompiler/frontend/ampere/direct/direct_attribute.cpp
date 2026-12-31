// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>

#include "yuzu_shader_recompiler/frontend/ampere/direct/visitor.h"
#include "yuzu_shader_recompiler/program_header.h"

namespace Shader::Ampere {

void Visitor::IPA() {
    // Rd = the varying at attribute (bits 64-71) * 4. Bits 76-77: sample location (0 default,
    // 1 centroid, 2 offset by the register at 32), 78-79: 0 pass, 1 constant. 81-83 a predicate
    // result, unused by the shaders seen.
    //
    // IPA.PASS of a perspective varying gives the value times W; the shader then multiplies by
    // 1/W itself (there is no IPA.MUL on SM70 and later). The IR's attribute is the perspective
    // correct value, so it is multiplied by W here, as the Maxwell translator does.
    Require(Bits(76, 2) <= 1, "IPA sample offset");
    Require(Bits(79, 1) == 0, "IPA interpolation mode");
    Require(VReg(32) == IR::Reg::RZ, "IPA offset register");
    Require(Bits(81, 3) == 7, "IPA predicate result");
    // Bits 24-31 are zero in every IPA seen (Mesa NAK leaves them clear too)
    Require(Bits(24, 8) == 0, "IPA bits 24-31");
    const IR::Attribute attribute{static_cast<IR::Attribute>(Bits(64, 8))};
    IR::F32 value = ir.GetAttribute(attribute);
    if (IR::IsGeneric(attribute)) {
        const ProgramHeader& sph{env.SPH()};
        const uint32_t attr_index{IR::GenericAttributeIndex(attribute)};
        const std::array input_map{sph.ps.GenericInputMap(attr_index)};
        // The components of an input share their mode, which the header may only give for some
        const auto used = std::ranges::find_if(input_map,
                                               [](PixelImap imap) { return imap != PixelImap::Unused; });
        const PixelImap mode = used != input_map.end() ? *used : PixelImap::Perspective;
        if (mode == PixelImap::Perspective) {
            value = ir.FPMul(value, ir.GetAttribute(IR::Attribute::PositionW));
        }
    }
    F(Dst(), value);
}

void Visitor::ALD() {
    // Rd.. = a[offset] of the vertex in the register at 32. Bits: 24-31 an index register,
    // 40-49 byte offset, 74-75 components - 1, 76 patch, 77 physical, 79 output
    Require(!Bit(77), "ALD physical address");
    Require(!Bit(79), "ALD output");
    Require(VReg(24) == IR::Reg::RZ, "ALD indexed");
    const uint32_t offset = Bits(40, 10);
    Require(offset % 4 == 0, "ALD unaligned offset");
    const uint32_t count = Bits(74, 2) + 1;
    const IR::U32 vertex = X(VReg(32));
    const IR::Reg dst = Dst();
    for (uint32_t i = 0; i < count; ++i) {
        if (Bit(76)) {
            F(Next(dst, static_cast<int>(i)), ir.GetPatch(static_cast<IR::Patch>(offset / 4 + i)));
        } else {
            F(Next(dst, static_cast<int>(i)), ir.GetAttribute(static_cast<IR::Attribute>(offset / 4 + i), vertex));
        }
    }
}

void Visitor::AST() {
    // a[offset] = Rs.. (Rs at 32), vertex at 64, index register at 24
    if (env.ShaderStage() == Stage::Fragment || env.ShaderStage() == Stage::Compute) {
        return;
    }
    Require(!Bit(77), "AST physical address");
    Require(VReg(24) == IR::Reg::RZ, "AST indexed");
    const uint32_t offset = Bits(40, 10);
    Require(offset % 4 == 0, "AST unaligned offset");
    const uint32_t count = Bits(74, 2) + 1;
    // a[0x5c] has no Maxwell meaning: Ampere uses it for a per-primitive value such as the
    // shading rate. Nothing reads it back, so dropping the store keeps full rate shading.
    if (offset == 0x5c && count == 1) {
        return;
    }
    const IR::U32 vertex = X(VReg(64));
    const IR::Reg data = VReg(32);
    for (uint32_t i = 0; i < count; ++i) {
        const IR::F32 value = F(Next(data, static_cast<int>(i)));
        if (Bit(76)) {
            ir.SetPatch(static_cast<IR::Patch>(offset / 4 + i), value);
        } else {
            ir.SetAttribute(static_cast<IR::Attribute>(offset / 4 + i), value, vertex);
        }
    }
}

void Visitor::ISBERD() {
    Unsupported("ISBERD");
}

void Visitor::ISBEWR() {
    Unsupported("ISBEWR");
}

void Visitor::EXIT() {
    // Bits 84-85 select special exits (none seen); a fragment program's outputs are in R0 and up
    // as its header lays them out
    Require(Bits(84, 2) == 0, "EXIT mode");
    if (env.ShaderStage() != Stage::Fragment) {
        return;
    }
    const ProgramHeader sph{env.SPH()};
    IR::Reg src_reg{IR::Reg::R0};
    for (uint32_t render_target = 0; render_target < 8; ++render_target) {
        if (!sph.ps.HasOutputComponents(render_target)) {
            continue;
        }
        const std::array<bool, 4> mask{sph.ps.EnabledOutputComponents(render_target)};
        for (uint32_t component = 0; component < 4; ++component) {
            if (mask[component]) {
                ir.SetFragColor(render_target, component, F(src_reg));
            }
            ++src_reg;
        }
    }
    if (sph.ps.omap.sample_mask != 0) {
        ir.SetSampleMask(X(src_reg));
    }
    if (sph.ps.omap.depth != 0) {
        ir.SetFragDepth(F(src_reg + 1));
    }
}

void Visitor::CS2R() {
    // Index at 72-79, bit 80 .64; only SRZ (0xff, zero) is seen
    Require(Bits(72, 8) == 0xff, "CS2R register");
    const IR::Reg dst = Dst();
    X(dst, ir.Imm32(0));
    if (Bit(80)) {
        X(Next(dst), ir.Imm32(0));
    }
}

void Visitor::S2R() {
    // S2R (0x919) and S2UR (0x9c3, a uniform destination); index at 72-79, numbered as Maxwell's
    const uint32_t sr = Bits(72, 8);
    const IR::Reg dst = Opcode() == 0x9c3 ? UReg(16) : VReg(16);
    if (sr == 0x84) {
        // SR_VARIABLE_RATE: the shading rate; full rate, one sample per pixel
        X(dst, ir.Imm32(0x00010100));
        return;
    }
    X(dst, Maxwell::ReadSpecialRegister(ir, sr));
}

void Visitor::R2UR() {
    // URd = Ra; the value is uniform across the warp where the program uses it
    X(UReg(16), X(VReg(24)));
}

void Visitor::VOTE() {
    // VOTE (0x806) and VOTEU (0x886, uniform destinations): op at 72-73 (0 all, 1 any, 2 eq),
    // the vote predicate at 81-83, the input predicate at 87-90; Rd = the ballot
    const bool uniform = Opcode() == 0x886;
    const IR::U1 pred = Pred(VPredAt(87, 90));
    IR::U1 vote;
    switch (Bits(72, 2)) {
    case 0:
        vote = ir.VoteAll(pred);
        break;
    case 1:
        vote = ir.VoteAny(pred);
        break;
    case 2:
        vote = ir.VoteEqual(pred);
        break;
    default:
        Unsupported("VOTE operation");
    }
    if (Bits(81, 3) != 7) {
        SetPred(81, vote, uniform);
    }
    X(uniform ? UReg(16) : VReg(16), ir.SubgroupBallot(pred));
}

void Visitor::SHFL() {
    // Value at 24; lane: register at 32 or immediate at 53-57; c (clamp in bits 0-4, segment mask
    // in 8-12): register at 64 or immediate at 40-52; mode at 58-59; in-bounds predicate at 81
    const uint32_t opcode = Opcode();
    const bool lane_imm = opcode == 0x989 || opcode == 0xf89;
    const bool c_imm = opcode == 0x589 || opcode == 0xf89;
    const IR::U32 lane = lane_imm ? ir.Imm32(Bits(53, 5)) : X(VReg(32));
    const IR::U32 c = c_imm ? ir.Imm32(Bits(40, 13)) : X(VReg(64));
    const IR::U32 value = X(VReg(24));
    const IR::U32 clamp = ir.BitFieldExtract(c, ir.Imm32(0), ir.Imm32(5));
    const IR::U32 segment = ir.BitFieldExtract(c, ir.Imm32(8), ir.Imm32(5));
    IR::U32 result;
    switch (Bits(58, 2)) {
    case 0:
        result = ir.ShuffleIndex(value, lane, clamp, segment);
        break;
    case 1:
        result = ir.ShuffleUp(value, lane, clamp, segment);
        break;
    case 2:
        result = ir.ShuffleDown(value, lane, clamp, segment);
        break;
    default:
        result = ir.ShuffleButterfly(value, lane, clamp, segment);
        break;
    }
    if (Bits(81, 3) != 7) {
        SetPred(81, ir.GetInBoundsFromOp(result), false);
    }
    X(Dst(), result);
}

void Visitor::REDUX() {
    Unsupported("REDUX");
}

} // namespace Shader::Ampere
