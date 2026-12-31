// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/decoding.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/common_funcs.h"

namespace Shader::Ampere {

/// One operand slot of an ALU instruction after its form is decoded
struct Operand {
    enum class Kind { Reg, Imm, Cbuf };
    Kind kind{};
    IR::Reg reg{IR::Reg::RZ}; // Reg (a uniform register maps to R256 and up)
    uint32_t imm{};           // Imm
    uint32_t bank{};          // Cbuf, when not indexed by a uniform register
    bool bank_indexed{};      // Cbuf, the bank comes from the uniform register `reg`
    uint32_t offset{};        // Cbuf byte offset
    bool abs{};
    bool neg{};
};

/// Translates one Ampere instruction into IR. Control flow is in the CFG; this only emits what
/// an instruction does when it runs.
class Visitor {
public:
    Visitor(Environment& env_, IR::Block& block, const Instruction& insn_, uint32_t index_)
        : env{env_}, ir(block), insn{insn_}, index{index_} {}

    void Translate();

    Environment& env;
    IR::IREmitter ir;
    Instruction insn;
    uint32_t index;

    // Fields
    [[nodiscard]] uint32_t Bits(uint32_t offset, uint32_t count) const {
        return insn.Bits(offset, count);
    }
    [[nodiscard]] bool Bit(uint32_t offset) const {
        return insn.Bits(offset, 1) != 0;
    }
    [[nodiscard]] uint32_t Opcode() const {
        return insn.Bits(0, 12);
    }
    [[nodiscard]] uint32_t Form() const {
        return insn.Bits(9, 3);
    }
    [[nodiscard]] bool IsUniform() const {
        return IsUniformDatapath(Opcode());
    }

    [[noreturn]] void Unsupported(const char* what) const;
    void Require(bool condition, const char* what) const {
        if (!condition) {
            Unsupported(what);
        }
    }

    // Registers
    [[nodiscard]] IR::Reg VReg(uint32_t bit) const {
        return RegisterOf(insn.Bits(bit, 8), false);
    }
    [[nodiscard]] IR::Reg UReg(uint32_t bit) const {
        return RegisterOf(insn.Bits(bit, 6), true);
    }
    /// The register at bit, uniform for uniform datapath instructions
    [[nodiscard]] IR::Reg RegAt(uint32_t bit) const {
        return IsUniform() ? UReg(bit) : VReg(bit);
    }
    [[nodiscard]] IR::Reg Dst() const {
        return RegAt(16);
    }

    [[nodiscard]] IR::U32 X(IR::Reg reg);
    void X(IR::Reg reg, const IR::U32& value);
    [[nodiscard]] IR::F32 F(IR::Reg reg);
    void F(IR::Reg reg, const IR::F32& value);
    [[nodiscard]] IR::U64 L(IR::Reg reg);
    void L(IR::Reg reg, const IR::U64& value);
    /// The register after reg in its file (pairs and vectors)
    [[nodiscard]] static IR::Reg Next(IR::Reg reg, int count = 1);

    // Predicates
    [[nodiscard]] PredOperand PredAt(uint32_t index_bit, uint32_t not_bit) const {
        return Ampere::PredAt(insn, index_bit, not_bit, IsUniform());
    }
    [[nodiscard]] PredOperand VPredAt(uint32_t index_bit, uint32_t not_bit) const {
        return Ampere::PredAt(insn, index_bit, not_bit, false);
    }
    [[nodiscard]] IR::U1 Pred(const PredOperand& pred);
    /// Writes a predicate destination field (3 bits; 7 discards)
    void SetPred(uint32_t index_bit, const IR::U1& value, bool uniform);
    void SetPred(uint32_t index_bit, const IR::U1& value) {
        SetPred(index_bit, value, IsUniform());
    }

    // ALU operands: A at bit 24, and B and C as the form places them
    [[nodiscard]] Operand OperandA() const;
    [[nodiscard]] Operand OperandB() const;
    [[nodiscard]] Operand OperandC() const;
    [[nodiscard]] IR::U32 Value(const Operand& operand);
    [[nodiscard]] IR::F32 FloatValue(const Operand& operand);
    [[nodiscard]] IR::U32 A() {
        return Value(OperandA());
    }
    [[nodiscard]] IR::U32 B() {
        return Value(OperandB());
    }
    [[nodiscard]] IR::U32 C() {
        return Value(OperandC());
    }
    [[nodiscard]] IR::F32 FA() {
        return FloatValue(OperandA());
    }
    [[nodiscard]] IR::F32 FB() {
        return FloatValue(OperandB());
    }
    [[nodiscard]] IR::F32 FC() {
        return FloatValue(OperandC());
    }
    /// Constant buffer word at a byte offset of the bank (or the bank from a uniform register)
    [[nodiscard]] IR::U32 CbufValue(const Operand& operand, uint32_t extra_offset = 0);

    // Packed half operands: a pair of floats, one per lane, after the swizzle (0 H1_H0, 1 F32,
    // 2 H0_H0, 3 H1_H1) and the absolute and negate modifiers
    using HalfPair = std::array<IR::F32, 2>;
    [[nodiscard]] HalfPair Halves(const Operand& operand, uint32_t swizzle);
    /// The half source at bit 24: swizzle 74-75, absolute 73, negate 72
    [[nodiscard]] HalfPair HalfA();
    /// The half source in bits 32-63 (register, immediate pair, constant buffer or uniform
    /// register as the form gives): swizzle 60-61, absolute 62, negate 63
    [[nodiscard]] HalfPair HalfAt32();
    /// The half register at bit 64: swizzle 81-82, absolute 83, negate 84
    [[nodiscard]] HalfPair HalfAt64();
    void HalfAddMultiply(bool multiply);

    // Float controls
    [[nodiscard]] IR::FpRounding Rounding(uint32_t bit) const;
    [[nodiscard]] IR::FpControl FpControl(uint32_t rounding_bit, bool ftz) const {
        return IR::FpControl{
            .no_contraction = true,
            .rounding = Rounding(rounding_bit),
            .fmz_mode = ftz ? IR::FmzMode::FTZ : IR::FmzMode::None,
        };
    }

    // Instructions, by group
    void MOV();
    void SEL();
    void FSEL();
    void FADD();
    void FMUL();
    void FFMA();
    void FMNMX();
    void FSETP();
    void FSET();
    void MUFU();
    void FRND();
    void F2I();
    void I2F();
    void I2FP();
    void F2F();
    void F2FP();
    void F2IP();
    void FSWZADD();
    void HADD2();
    void HMUL2();
    void HFMA2();
    void HMNMX2();
    void HSETP2();
    void HMMA();
    void MOVM();
    void IADD3();
    void IMAD();
    void IMAD_WIDE();
    void IMAD_HI();
    void IMNMX();
    void IABS();
    void ISETP();
    void LOP3();
    void SHF();
    void LEA();
    void PRMT();
    void SGXT();
    void POPC();
    void FLO();
    void BREV();
    void PLOP3();
    void P2R();
    void R2P();
    void CS2R();
    void S2R();
    void R2UR();
    void UP2UR();
    void UPLOP3();
    void VOTE();
    void SHFL();
    void REDUX();
    void LDC();
    void ULDC();
    void LDG();
    void STG();
    void LDL();
    void STL();
    void LDS();
    void LDSM();
    void STS();
    void ATOMG();
    void RED();
    void MEMBAR();
    void BAR();
    void IPA();
    void ALD();
    void AST();
    void ISBERD();
    void ISBEWR();
    void EXIT();
    void TEX();
    void TLD();
    void TLD4();
    void TMML();
    void TXD();
    void TXQ();
    void SULD();
    void SUST();
};

} // namespace Shader::Ampere
