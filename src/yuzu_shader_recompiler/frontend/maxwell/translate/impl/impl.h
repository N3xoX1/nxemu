// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/maxwell/instruction.h"

namespace Shader::Maxwell {

enum class CompareOp : uint64_t {
    False,
    LessThan,
    Equal,
    LessThanEqual,
    GreaterThan,
    NotEqual,
    GreaterThanEqual,
    True,
};

enum class BooleanOp : uint64_t {
    AND,
    OR,
    XOR,
};

enum class PredicateOp : uint64_t {
    False,
    True,
    Zero,
    NonZero,
};

enum class FPCompareOp : uint64_t {
    F,
    LT,
    EQ,
    LE,
    GT,
    NE,
    GE,
    NUM,
    Nan,
    LTU,
    EQU,
    LEU,
    GTU,
    NEU,
    GEU,
    T,
};

class TranslatorVisitor {
public:
    explicit TranslatorVisitor(Environment& env_, IR::Block& block) : env{env_}, ir(block) {}

    Environment& env;
    IR::IREmitter ir;

    void AL2P(uint64_t insn);
    void ALD(uint64_t insn);
    void AST(uint64_t insn);
    void ATOM_cas(uint64_t insn);
    void ATOM(uint64_t insn);
    void ATOMS_cas(uint64_t insn);
    void ATOMS(uint64_t insn);
    void B2R(uint64_t insn);
    void BAR(uint64_t insn);
    void BFE_reg(uint64_t insn);
    void BFE_cbuf(uint64_t insn);
    void BFE_imm(uint64_t insn);
    void BFI_reg(uint64_t insn);
    void BFI_rc(uint64_t insn);
    void BFI_cr(uint64_t insn);
    void BFI_imm(uint64_t insn);
    void BPT(uint64_t insn);
    void BRA(uint64_t insn);
    void BRK(uint64_t insn);
    void BRX(uint64_t insn);
    void CAL();
    void CCTL(uint64_t insn);
    void CCTLL(uint64_t insn);
    void CCTLT(uint64_t insn);
    void CONT(uint64_t insn);
    void CS2R(uint64_t insn);
    void CSET(uint64_t insn);
    void CSETP(uint64_t insn);
    void DADD_reg(uint64_t insn);
    void DADD_cbuf(uint64_t insn);
    void DADD_imm(uint64_t insn);
    void DEPBAR();
    void DFMA_reg(uint64_t insn);
    void DFMA_rc(uint64_t insn);
    void DFMA_cr(uint64_t insn);
    void DFMA_imm(uint64_t insn);
    void DMNMX_reg(uint64_t insn);
    void DMNMX_cbuf(uint64_t insn);
    void DMNMX_imm(uint64_t insn);
    void DMUL_reg(uint64_t insn);
    void DMUL_cbuf(uint64_t insn);
    void DMUL_imm(uint64_t insn);
    void DSET_reg(uint64_t insn);
    void DSET_cbuf(uint64_t insn);
    void DSET_imm(uint64_t insn);
    void DSETP_reg(uint64_t insn);
    void DSETP_cbuf(uint64_t insn);
    void DSETP_imm(uint64_t insn);
    void EXIT();
    void F2F_reg(uint64_t insn);
    void F2F_cbuf(uint64_t insn);
    void F2F_imm(uint64_t insn);
    void F2I_reg(uint64_t insn);
    void F2I_cbuf(uint64_t insn);
    void F2I_imm(uint64_t insn);
    void FADD_reg(uint64_t insn);
    void FADD_cbuf(uint64_t insn);
    void FADD_imm(uint64_t insn);
    void FADD32I(uint64_t insn);
    void FCHK_reg(uint64_t insn);
    void FCHK_cbuf(uint64_t insn);
    void FCHK_imm(uint64_t insn);
    void FCMP_reg(uint64_t insn);
    void FCMP_rc(uint64_t insn);
    void FCMP_cr(uint64_t insn);
    void FCMP_imm(uint64_t insn);
    void FFMA_reg(uint64_t insn);
    void FFMA_rc(uint64_t insn);
    void FFMA_cr(uint64_t insn);
    void FFMA_imm(uint64_t insn);
    void FFMA32I(uint64_t insn);
    void FLO_reg(uint64_t insn);
    void FLO_cbuf(uint64_t insn);
    void FLO_imm(uint64_t insn);
    void FMNMX_reg(uint64_t insn);
    void FMNMX_cbuf(uint64_t insn);
    void FMNMX_imm(uint64_t insn);
    void FMUL_reg(uint64_t insn);
    void FMUL_cbuf(uint64_t insn);
    void FMUL_imm(uint64_t insn);
    void FMUL32I(uint64_t insn);
    void FSET_reg(uint64_t insn);
    void FSET_cbuf(uint64_t insn);
    void FSET_imm(uint64_t insn);
    void FSETP_reg(uint64_t insn);
    void FSETP_cbuf(uint64_t insn);
    void FSETP_imm(uint64_t insn);
    void FSWZADD(uint64_t insn);
    void GETCRSPTR(uint64_t insn);
    void GETLMEMBASE(uint64_t insn);
    void HADD2_reg(uint64_t insn);
    void HADD2_cbuf(uint64_t insn);
    void HADD2_imm(uint64_t insn);
    void HADD2_32I(uint64_t insn);
    void HFMA2_reg(uint64_t insn);
    void HFMA2_rc(uint64_t insn);
    void HFMA2_cr(uint64_t insn);
    void HFMA2_imm(uint64_t insn);
    void HFMA2_32I(uint64_t insn);
    void HMUL2_reg(uint64_t insn);
    void HMUL2_cbuf(uint64_t insn);
    void HMUL2_imm(uint64_t insn);
    void HMUL2_32I(uint64_t insn);
    void HSET2_reg(uint64_t insn);
    void HSET2_cbuf(uint64_t insn);
    void HSET2_imm(uint64_t insn);
    void HSETP2_reg(uint64_t insn);
    void HSETP2_cbuf(uint64_t insn);
    void HSETP2_imm(uint64_t insn);
    void I2F_reg(uint64_t insn);
    void I2F_cbuf(uint64_t insn);
    void I2F_imm(uint64_t insn);
    void I2I_reg(uint64_t insn);
    void I2I_cbuf(uint64_t insn);
    void I2I_imm(uint64_t insn);
    void IADD_reg(uint64_t insn);
    void IADD_cbuf(uint64_t insn);
    void IADD_imm(uint64_t insn);
    void IADD3_reg(uint64_t insn);
    void IADD3_cbuf(uint64_t insn);
    void IADD3_imm(uint64_t insn);
    void IADD32I(uint64_t insn);
    void ICMP_reg(uint64_t insn);
    void ICMP_rc(uint64_t insn);
    void ICMP_cr(uint64_t insn);
    void ICMP_imm(uint64_t insn);
    void IDE(uint64_t insn);
    void IDP_reg(uint64_t insn);
    void IDP_imm(uint64_t insn);
    void IMAD_reg(uint64_t insn);
    void IMAD_rc(uint64_t insn);
    void IMAD_cr(uint64_t insn);
    void IMAD_imm(uint64_t insn);
    void IMAD32I(uint64_t insn);
    void IMADSP_reg(uint64_t insn);
    void IMADSP_rc(uint64_t insn);
    void IMADSP_cr(uint64_t insn);
    void IMADSP_imm(uint64_t insn);
    void IMNMX_reg(uint64_t insn);
    void IMNMX_cbuf(uint64_t insn);
    void IMNMX_imm(uint64_t insn);
    void IMUL_reg(uint64_t insn);
    void IMUL_cbuf(uint64_t insn);
    void IMUL_imm(uint64_t insn);
    void IMUL32I(uint64_t insn);
    void IPA(uint64_t insn);
    void ISBERD(uint64_t insn);
    void ISBE_nx2(uint64_t insn);
    void ISCADD_reg(uint64_t insn);
    void ISCADD_cbuf(uint64_t insn);
    void ISCADD_imm(uint64_t insn);
    void ISCADD32I(uint64_t insn);
    void ISET_reg(uint64_t insn);
    void ISET_cbuf(uint64_t insn);
    void ISET_imm(uint64_t insn);
    void ISETP_reg(uint64_t insn);
    void ISETP_cbuf(uint64_t insn);
    void ISETP_imm(uint64_t insn);
    void JCAL(uint64_t insn);
    void JMP(uint64_t insn);
    void JMX(uint64_t insn);
    void KIL();
    void LD(uint64_t insn);
    void LDC(uint64_t insn);
    void LDG(uint64_t insn);
    void LDL(uint64_t insn);
    void LDS(uint64_t insn);
    void LEA_hi_reg(uint64_t insn);
    void LEA_hi_cbuf(uint64_t insn);
    void LEA_lo_reg(uint64_t insn);
    void LEA_lo_cbuf(uint64_t insn);
    void LEA_lo_imm(uint64_t insn);
    void LEPC(uint64_t insn);
    void LONGJMP(uint64_t insn);
    void LOP_reg(uint64_t insn);
    void LOP_cbuf(uint64_t insn);
    void LOP_imm(uint64_t insn);
    void LOP3_reg(uint64_t insn);
    void LOP3_cbuf(uint64_t insn);
    void LOP3_imm(uint64_t insn);
    void LOP32I(uint64_t insn);
    void MEMBAR(uint64_t insn);
    void MOV_reg(uint64_t insn);
    void MOV_cbuf(uint64_t insn);
    void MOV_imm(uint64_t insn);
    void MOV32I(uint64_t insn);
    void MUFU(uint64_t insn);
    void NOP(uint64_t insn);
    void OUT_reg(uint64_t insn);
    void OUT_cbuf(uint64_t insn);
    void OUT_imm(uint64_t insn);
    void P2R_reg(uint64_t insn);
    void P2R_cbuf(uint64_t insn);
    void P2R_imm(uint64_t insn);
    void PBK();
    void PCNT();
    void PEXIT(uint64_t insn);
    void PIXLD(uint64_t insn);
    void PLONGJMP(uint64_t insn);
    void POPC_reg(uint64_t insn);
    void POPC_cbuf(uint64_t insn);
    void POPC_imm(uint64_t insn);
    void PRET(uint64_t insn);
    void PRMT_reg(uint64_t insn);
    void PRMT_rc(uint64_t insn);
    void PRMT_cr(uint64_t insn);
    void PRMT_imm(uint64_t insn);
    void PSET(uint64_t insn);
    void PSETP(uint64_t insn);
    void R2B(uint64_t insn);
    void R2P_reg(uint64_t insn);
    void R2P_cbuf(uint64_t insn);
    void R2P_imm(uint64_t insn);
    void RAM(uint64_t insn);
    void RED(uint64_t insn);
    void RET(uint64_t insn);
    void RRO_reg(uint64_t insn);
    void RRO_cbuf(uint64_t insn);
    void RRO_imm(uint64_t insn);
    void RTT(uint64_t insn);
    void S2R(uint64_t insn);
    void SAM(uint64_t insn);
    void SEL_reg(uint64_t insn);
    void SEL_cbuf(uint64_t insn);
    void SEL_imm(uint64_t insn);
    void SETCRSPTR(uint64_t insn);
    void SETLMEMBASE(uint64_t insn);
    void SHF_l_reg(uint64_t insn);
    void SHF_l_imm(uint64_t insn);
    void SHF_r_reg(uint64_t insn);
    void SHF_r_imm(uint64_t insn);
    void SHFL(uint64_t insn);
    void SHL_reg(uint64_t insn);
    void SHL_cbuf(uint64_t insn);
    void SHL_imm(uint64_t insn);
    void SHR_reg(uint64_t insn);
    void SHR_cbuf(uint64_t insn);
    void SHR_imm(uint64_t insn);
    void SSY();
    void ST(uint64_t insn);
    void STG(uint64_t insn);
    void STL(uint64_t insn);
    void STP(uint64_t insn);
    void STS(uint64_t insn);
    void SUATOM(uint64_t insn);
    void SUATOM_cas(uint64_t insn);
    void SULD(uint64_t insn);
    void SURED(uint64_t insn);
    void SUST(uint64_t insn);
    void SYNC(uint64_t insn);
    void TEX(uint64_t insn);
    void TEX_b(uint64_t insn);
    void TENSOR_MUL_ADD(uint64_t insn);
    void TEXS(uint64_t insn);
    void TLD(uint64_t insn);
    void TLD_b(uint64_t insn);
    void TLD4(uint64_t insn);
    void TLD4_b(uint64_t insn);
    void TLD4S(uint64_t insn);
    void TLDS(uint64_t insn);
    void TMML(uint64_t insn);
    void TMML_b(uint64_t insn);
    void TXA(uint64_t insn);
    void TXD(uint64_t insn);
    void TXD_b(uint64_t insn);
    void TXQ(uint64_t insn);
    void TXQ_b(uint64_t insn);
    void VABSDIFF(uint64_t insn);
    void VABSDIFF4(uint64_t insn);
    void VADD(uint64_t insn);
    void VMAD(uint64_t insn);
    void VMNMX(uint64_t insn);
    void VOTE(uint64_t insn);
    void VOTE_vtg(uint64_t insn);
    void VSET(uint64_t insn);
    void VSETP(uint64_t insn);
    void VSHL(uint64_t insn);
    void VSHR(uint64_t insn);
    void XMAD_reg(uint64_t insn);
    void XMAD_rc(uint64_t insn);
    void XMAD_cr(uint64_t insn);
    void XMAD_imm(uint64_t insn);

    [[nodiscard]] IR::U32 X(IR::Reg reg);
    [[nodiscard]] IR::U64 L(IR::Reg reg);
    [[nodiscard]] IR::F32 F(IR::Reg reg);
    [[nodiscard]] IR::F64 D(IR::Reg reg);

    void X(IR::Reg dest_reg, const IR::U32& value);
    void L(IR::Reg dest_reg, const IR::U64& value);
    void F(IR::Reg dest_reg, const IR::F32& value);
    void D(IR::Reg dest_reg, const IR::F64& value);

    [[nodiscard]] IR::U32 GetReg8(uint64_t insn);
    [[nodiscard]] IR::U32 GetReg20(uint64_t insn);
    [[nodiscard]] IR::U32 GetReg39(uint64_t insn);
    [[nodiscard]] IR::F32 GetFloatReg8(uint64_t insn);
    [[nodiscard]] IR::F32 GetFloatReg20(uint64_t insn);
    [[nodiscard]] IR::F32 GetFloatReg39(uint64_t insn);
    [[nodiscard]] IR::F64 GetDoubleReg20(uint64_t insn);
    [[nodiscard]] IR::F64 GetDoubleReg39(uint64_t insn);

    [[nodiscard]] IR::U32 GetCbuf(uint64_t insn);
    [[nodiscard]] IR::F32 GetFloatCbuf(uint64_t insn);
    [[nodiscard]] IR::F64 GetDoubleCbuf(uint64_t insn);
    [[nodiscard]] IR::U64 GetPackedCbuf(uint64_t insn);

    [[nodiscard]] IR::U32 GetImm20(uint64_t insn);
    [[nodiscard]] IR::F32 GetFloatImm20(uint64_t insn);
    [[nodiscard]] IR::F64 GetDoubleImm20(uint64_t insn);
    [[nodiscard]] IR::U64 GetPackedImm20(uint64_t insn);

    [[nodiscard]] IR::U32 GetImm32(uint64_t insn);
    [[nodiscard]] IR::F32 GetFloatImm32(uint64_t insn);

    void SetZFlag(const IR::U1& value);
    void SetSFlag(const IR::U1& value);
    void SetCFlag(const IR::U1& value);
    void SetOFlag(const IR::U1& value);

    void ResetZero();
    void ResetSFlag();
    void ResetCFlag();
    void ResetOFlag();
};

} // namespace Shader::Maxwell
