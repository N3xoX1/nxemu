// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <optional>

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
    // Bits 24-31: a uniform register added to the attribute address (nvdisasm: a[UR4+0x84]).
    // 0 names UR0, which none of the OoT and DK Bananza programs ever write (compilers allocate
    // uniform registers from UR4), so it is read as no index, as are URZ (0x3f) and 0xff.
    const uint32_t index_field = Bits(24, 8);
    const bool indexed = index_field != 0 && index_field != 0x3f && index_field != 0xff;
    Require(index_field < 0x40 || index_field == 0xff, "IPA index register");
    const ProgramHeader& sph{env.SPH()};
    // The components of an input share their mode, which the header may only give for some
    const auto input_mode = [&](uint32_t attr_index) {
        const std::array input_map{sph.ps.GenericInputMap(attr_index)};
        const auto used = std::ranges::find_if(input_map,
                                               [](PixelImap imap) { return imap != PixelImap::Unused; });
        return used != input_map.end() ? std::optional<PixelImap>{*used} : std::nullopt;
    };
    const IR::Attribute attribute{static_cast<IR::Attribute>(Bits(64, 8))};
    IR::F32 value;
    bool perspective = false;
    if (indexed) {
        // Any declared generic input may be addressed: they must agree on perspective
        Require(IR::IsGeneric(attribute), "IPA indexed system value");
        std::optional<bool> all_perspective;
        for (uint32_t index = 0; index < IR::NUM_GENERICS; ++index) {
            if (const auto mode = input_mode(index)) {
                const bool is_perspective = *mode == PixelImap::Perspective;
                Require(!all_perspective || *all_perspective == is_perspective, "IPA indexed mixed modes");
                all_perspective = is_perspective;
            }
        }
        perspective = all_perspective.value_or(true);
        value = ir.GetAttributeIndexed(ir.IAdd(X(UReg(24)), ir.Imm32(Bits(64, 8) * 4)));
    } else {
        value = ir.GetAttribute(attribute);
        if (IR::IsGeneric(attribute)) {
            perspective = input_mode(IR::GenericAttributeIndex(attribute)).value_or(PixelImap::Perspective) ==
                          PixelImap::Perspective;
        }
    }
    if (perspective) {
        value = ir.FPMul(value, ir.GetAttribute(IR::Attribute::PositionW));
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

void Visitor::REDUX() {
    // REDUX URd, Ra: Ra combined over the active lanes of the warp, into a uniform register. The
    // operation at 78-80 (0 AND, 1 OR, 2 XOR, 3 SUM modulo 2^32, 4 MIN, 5 MAX; nvdisasm), 73 .S32
    // for MIN and MAX. Done as the ballot of the active lanes and a read of each lane: inactive
    // lanes are skipped, as the host has no defined value for them.
    Require(insn.words[1] == 0 && (insn.words[2] & ~0x1c200u) == 0, "REDUX mode");
    const uint32_t operation = Bits(78, 3);
    Require(operation <= 5, "REDUX operation");
    const bool is_signed = Bit(73);
    const IR::U32 value = X(VReg(24));
    const IR::U32 active = ir.SubgroupBallot(ir.Imm1(true));
    static constexpr std::array<uint32_t, 6> identities{~0u, 0u, 0u, 0u, ~0u, 0u};
    IR::U32 result = ir.Imm32(operation == 4 && is_signed ? 0x7fffffffu
                              : operation == 5 && is_signed ? 0x80000000u
                                                            : identities[operation]);
    for (uint32_t lane = 0; lane < 32; ++lane) {
        const IR::U32 other = ir.ShuffleIndex(value, ir.Imm32(lane), ir.Imm32(31), ir.Imm32(0));
        IR::U32 combined;
        switch (operation) {
        case 0:
            combined = ir.BitwiseAnd(result, other);
            break;
        case 1:
            combined = ir.BitwiseOr(result, other);
            break;
        case 2:
            combined = ir.BitwiseXor(result, other);
            break;
        case 3:
            combined = ir.IAdd(result, other);
            break;
        case 4:
            combined = ir.IMin(result, other, is_signed);
            break;
        default:
            combined = ir.IMax(result, other, is_signed);
            break;
        }
        const IR::U1 lane_active = ir.INotEqual(ir.BitwiseAnd(active, ir.Imm32(1u << lane)), ir.Imm32(0));
        result = IR::U32{ir.Select(lane_active, combined, result)};
    }
    X(UReg(16), result);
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

} // namespace Shader::Ampere
