// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/opcodes.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {

[[noreturn]] static void ThrowNotImplemented(Opcode opcode) {
    throw NotImplementedException("Instruction {} is not implemented", opcode);
}

void TranslatorVisitor::ATOMS_cas(uint64_t) {
    ThrowNotImplemented(Opcode::ATOMS_cas);
}

void TranslatorVisitor::B2R(uint64_t) {
    ThrowNotImplemented(Opcode::B2R);
}

void TranslatorVisitor::BPT(uint64_t) {
    ThrowNotImplemented(Opcode::BPT);
}

void TranslatorVisitor::BRA(uint64_t) {
    ThrowNotImplemented(Opcode::BRA);
}

void TranslatorVisitor::BRK(uint64_t) {
    ThrowNotImplemented(Opcode::BRK);
}

void TranslatorVisitor::CAL() {
    // CAL is a no-op
}

void TranslatorVisitor::CCTL(uint64_t) {
    ThrowNotImplemented(Opcode::CCTL);
}

void TranslatorVisitor::CCTLL(uint64_t) {
    ThrowNotImplemented(Opcode::CCTLL);
}

void TranslatorVisitor::CONT(uint64_t) {
    ThrowNotImplemented(Opcode::CONT);
}

void TranslatorVisitor::CCTLT(uint64_t) {
    ThrowNotImplemented(Opcode::CCTLT);
}

void TranslatorVisitor::TENSOR_MUL_ADD(uint64_t) {
    ThrowNotImplemented(Opcode::TENSOR_MUL_ADD);
}

void TranslatorVisitor::CS2R(uint64_t) {
    ThrowNotImplemented(Opcode::CS2R);
}

void TranslatorVisitor::FCHK_reg(uint64_t) {
    ThrowNotImplemented(Opcode::FCHK_reg);
}

void TranslatorVisitor::FCHK_cbuf(uint64_t) {
    ThrowNotImplemented(Opcode::FCHK_cbuf);
}

void TranslatorVisitor::FCHK_imm(uint64_t) {
    ThrowNotImplemented(Opcode::FCHK_imm);
}

void TranslatorVisitor::GETCRSPTR(uint64_t) {
    ThrowNotImplemented(Opcode::GETCRSPTR);
}

void TranslatorVisitor::GETLMEMBASE(uint64_t) {
    ThrowNotImplemented(Opcode::GETLMEMBASE);
}

void TranslatorVisitor::IDE(uint64_t) {
    ThrowNotImplemented(Opcode::IDE);
}

void TranslatorVisitor::IDP_reg(uint64_t) {
    ThrowNotImplemented(Opcode::IDP_reg);
}

void TranslatorVisitor::IDP_imm(uint64_t) {
    ThrowNotImplemented(Opcode::IDP_imm);
}

void TranslatorVisitor::IMAD_reg(uint64_t) {
    ThrowNotImplemented(Opcode::IMAD_reg);
}

void TranslatorVisitor::IMAD_rc(uint64_t) {
    ThrowNotImplemented(Opcode::IMAD_rc);
}

void TranslatorVisitor::IMAD_cr(uint64_t) {
    ThrowNotImplemented(Opcode::IMAD_cr);
}

void TranslatorVisitor::IMAD_imm(uint64_t) {
    ThrowNotImplemented(Opcode::IMAD_imm);
}

void TranslatorVisitor::IMAD32I(uint64_t) {
    ThrowNotImplemented(Opcode::IMAD32I);
}

void TranslatorVisitor::IMADSP_reg(uint64_t) {
    ThrowNotImplemented(Opcode::IMADSP_reg);
}

void TranslatorVisitor::IMADSP_rc(uint64_t) {
    ThrowNotImplemented(Opcode::IMADSP_rc);
}

void TranslatorVisitor::IMADSP_cr(uint64_t) {
    ThrowNotImplemented(Opcode::IMADSP_cr);
}

void TranslatorVisitor::IMADSP_imm(uint64_t) {
    ThrowNotImplemented(Opcode::IMADSP_imm);
}

void TranslatorVisitor::IMUL_reg(uint64_t) {
    ThrowNotImplemented(Opcode::IMUL_reg);
}

void TranslatorVisitor::IMUL_cbuf(uint64_t) {
    ThrowNotImplemented(Opcode::IMUL_cbuf);
}

void TranslatorVisitor::IMUL_imm(uint64_t) {
    ThrowNotImplemented(Opcode::IMUL_imm);
}

void TranslatorVisitor::JCAL(uint64_t) {
    ThrowNotImplemented(Opcode::JCAL);
}

void TranslatorVisitor::JMP(uint64_t) {
    ThrowNotImplemented(Opcode::JMP);
}

void TranslatorVisitor::KIL() {
    // KIL is a no-op
}

void TranslatorVisitor::LD(uint64_t) {
    ThrowNotImplemented(Opcode::LD);
}

void TranslatorVisitor::LEPC(uint64_t) {
    ThrowNotImplemented(Opcode::LEPC);
}

void TranslatorVisitor::LONGJMP(uint64_t) {
    ThrowNotImplemented(Opcode::LONGJMP);
}

void TranslatorVisitor::NOP(uint64_t) {
    // NOP is No-Op.
}

void TranslatorVisitor::PBK() {
    // PBK is a no-op
}

void TranslatorVisitor::PCNT() {
    // PCNT is a no-op
}

void TranslatorVisitor::PEXIT(uint64_t) {
    ThrowNotImplemented(Opcode::PEXIT);
}

void TranslatorVisitor::PLONGJMP(uint64_t) {
    ThrowNotImplemented(Opcode::PLONGJMP);
}

void TranslatorVisitor::PRET(uint64_t) {
    ThrowNotImplemented(Opcode::PRET);
}

void TranslatorVisitor::R2B(uint64_t) {
    ThrowNotImplemented(Opcode::R2B);
}

void TranslatorVisitor::RAM(uint64_t) {
    LOG_WARNING(Shader, "(STUBBED) RAM Instruction");
}

void TranslatorVisitor::RET(uint64_t) {
    ThrowNotImplemented(Opcode::RET);
}

void TranslatorVisitor::RTT(uint64_t) {
    ThrowNotImplemented(Opcode::RTT);
}

void TranslatorVisitor::SAM(uint64_t) {
    LOG_WARNING(Shader, "(STUBBED) SAM Instruction");
}

void TranslatorVisitor::SETCRSPTR(uint64_t) {
    ThrowNotImplemented(Opcode::SETCRSPTR);
}

void TranslatorVisitor::SETLMEMBASE(uint64_t) {
    ThrowNotImplemented(Opcode::SETLMEMBASE);
}

void TranslatorVisitor::SSY() {
    // SSY is a no-op
}

void TranslatorVisitor::ST(uint64_t) {
    ThrowNotImplemented(Opcode::ST);
}

void TranslatorVisitor::STP(uint64_t) {
    ThrowNotImplemented(Opcode::STP);
}

void TranslatorVisitor::SUATOM_cas(uint64_t) {
    ThrowNotImplemented(Opcode::SUATOM_cas);
}

void TranslatorVisitor::SYNC(uint64_t) {
    ThrowNotImplemented(Opcode::SYNC);
}

void TranslatorVisitor::TXA(uint64_t) {
    ThrowNotImplemented(Opcode::TXA);
}

void TranslatorVisitor::VABSDIFF(uint64_t) {
    ThrowNotImplemented(Opcode::VABSDIFF);
}

void TranslatorVisitor::VABSDIFF4(uint64_t) {
    ThrowNotImplemented(Opcode::VABSDIFF4);
}

void TranslatorVisitor::VADD(uint64_t) {
    ThrowNotImplemented(Opcode::VADD);
}

void TranslatorVisitor::VSET(uint64_t) {
    ThrowNotImplemented(Opcode::VSET);
}
void TranslatorVisitor::VSHL(uint64_t) {
    ThrowNotImplemented(Opcode::VSHL);
}

void TranslatorVisitor::VSHR(uint64_t) {
    ThrowNotImplemented(Opcode::VSHR);
}

} // namespace Shader::Maxwell
