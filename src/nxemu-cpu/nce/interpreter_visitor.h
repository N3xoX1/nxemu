// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2023 merryhime <https://mary.rs>
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <signal.h>
#if !defined(__APPLE__)
// fpsimd_context: bionic's signal.h includes it, glibc's does not.
#include <asm/sigcontext.h>
#endif
#include <span>
#include <unistd.h>

#include "dynarmic/ir/atomic_op.h"
#include "nce/visitor_base.h"
#include "nce/vector_register.h"
#include <array>
#include <cstdint>
#include <nxemu-module-spec/cpu.h>

namespace Core {

class InterpreterVisitor final : public VisitorBase {
public:
    explicit InterpreterVisitor(IMemory& memory, std::span<uint64_t, 31> regs,
                                std::span<VectorRegister, 32> fpsimd_regs, uint64_t& sp, const uint64_t& pc)
        : m_memory(memory), m_regs(regs), m_fpsimd_regs(fpsimd_regs), m_sp(sp), m_pc(pc) {}
    ~InterpreterVisitor() override = default;

    enum class MemOp {
        Load,
        Store,
        Prefetch,
    };

    VectorRegister GetVec(Vec v);
    uint64_t GetReg(Reg r);
    uint64_t GetSp();
    uint64_t GetPc();

    void SetVec(Vec v, VectorRegister value);
    void SetReg(Reg r, uint64_t value);
    void SetSp(uint64_t value);

    uint64_t ExtendReg(size_t bitsize, Reg reg, Imm<3> option, uint8_t shift);

    // SIMD structure transfers can fault on host pages shared by guest pages.
    bool StructureMultiple(bool load, bool Q, bool wback, Reg Rm, Imm<4> opcode, Imm<2> size,
                           Reg Rn, Vec Vt);
    bool StructureSingle(bool load, bool Q, bool wback, Reg Rm, unsigned count,
                         Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt,
                         bool replicate = false);
    bool STx_mult_1(bool Q, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) override;
    bool STx_mult_2(bool Q, Reg Rm, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST1_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST1_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST2_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST2_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST3_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST3_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST4_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool ST4_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LDx_mult_1(bool Q, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LDx_mult_2(bool Q, Reg Rm, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD1_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD1_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD1R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD1R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD2_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD2_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD2R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD2R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD3_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD3_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD3R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD3R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD4_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD4_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD4R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) override;
    bool LD4R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) override;

    // Loads and stores - Load/Store Exclusive
    bool Ordered(size_t size, bool L, bool o0, Reg Rn, Reg Rt);
    bool STLLR(Imm<2> size, Reg Rn, Reg Rt) override;
    bool STLR(Imm<2> size, Reg Rn, Reg Rt) override;
    bool LDLAR(Imm<2> size, Reg Rn, Reg Rt) override;
    bool LDAR(Imm<2> size, Reg Rn, Reg Rt) override;

    // Loads and stores - Atomic memory operations, compare and swap, load-acquire RCpc
    bool AtomicMemoryOperation(size_t size, Dynarmic::IR::AtomicOp op, Reg Rs, Reg Rn, Reg Rt);
    bool CompareAndSwap(size_t size, Reg Rs, Reg Rn, Reg Rt);
    bool LoadAcquireRCpc(size_t size, Reg Rn, Reg Rt);
    bool CASP(bool sz, bool L, Reg Rs, bool o0, Reg Rn, Reg Rt) override;
    bool CASB(bool L, Reg Rs, bool o0, Reg Rn, Reg Rt) override;
    bool CASH(bool L, Reg Rs, bool o0, Reg Rn, Reg Rt) override;
    bool CAS(bool sz, bool L, Reg Rs, bool o0, Reg Rn, Reg Rt) override;
    bool LDADDB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDCLRB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDEORB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSETB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSMAXB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSMINB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDUMAXB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDUMINB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool SWPB(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDAPRB(Reg Rn, Reg Rt) override;
    bool LDADDH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDCLRH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDEORH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSETH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSMAXH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSMINH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDUMAXH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDUMINH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool SWPH(bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDAPRH(Reg Rn, Reg Rt) override;
    bool LDADD(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDCLR(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDEOR(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSET(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSMAX(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDSMIN(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDUMAX(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDUMIN(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool SWP(bool sz, bool A, bool R, Reg Rs, Reg Rn, Reg Rt) override;
    bool LDAPR(bool sz, Reg Rn, Reg Rt) override;

    // Loads and stores - Load register (pointer authentication)
    bool LDRA(bool M, bool S, Imm<9> imm9, bool W, Reg Rn, Reg Rt) override;

    // Loads and stores - Load register (literal)
    bool LDR_lit_gen(bool opc_0, Imm<19> imm19, Reg Rt) override;
    bool LDR_lit_fpsimd(Imm<2> opc, Imm<19> imm19, Vec Vt) override;

    // SYS: Data Cache
    bool DC_ZVA(Reg Rt) override;

    // Loads and stores - Load/Store register pair
    bool STNP_LDNP_gen(Imm<1> upper_opc, Imm<1> L, Imm<7> imm7, Reg Rt2, Reg Rn, Reg Rt) override;
    bool STNP_LDNP_fpsimd(Imm<2> opc, Imm<1> L, Imm<7> imm7, Vec Vt2, Reg Rn, Vec Vt) override;
    bool STP_LDP_gen(Imm<2> opc, bool not_postindex, bool wback, Imm<1> L, Imm<7> imm7, Reg Rt2,
                     Reg Rn, Reg Rt) override;
    bool STP_LDP_fpsimd(Imm<2> opc, bool not_postindex, bool wback, Imm<1> L, Imm<7> imm7, Vec Vt2,
                        Reg Rn, Vec Vt) override;

    // Loads and stores - Load/Store register (immediate)
    bool RegisterImmediate(bool wback, bool postindex, size_t scale, uint64_t offset, Imm<2> size,
                           Imm<2> opc, Reg Rn, Reg Rt);
    bool STRx_LDRx_imm_1(Imm<2> size, Imm<2> opc, Imm<9> imm9, bool not_postindex, Reg Rn,
                         Reg Rt) override;
    bool STRx_LDRx_imm_2(Imm<2> size, Imm<2> opc, Imm<12> imm12, Reg Rn, Reg Rt) override;
    bool STURx_LDURx(Imm<2> size, Imm<2> opc, Imm<9> imm9, Reg Rn, Reg Rt) override;

    bool SIMDImmediate(bool wback, bool postindex, size_t scale, uint64_t offset, MemOp memop, Reg Rn,
                       Vec Vt);
    bool STR_imm_fpsimd_1(Imm<2> size, Imm<1> opc_1, Imm<9> imm9, bool not_postindex, Reg Rn,
                          Vec Vt) override;
    bool STR_imm_fpsimd_2(Imm<2> size, Imm<1> opc_1, Imm<12> imm12, Reg Rn, Vec Vt) override;
    bool LDR_imm_fpsimd_1(Imm<2> size, Imm<1> opc_1, Imm<9> imm9, bool not_postindex, Reg Rn,
                          Vec Vt) override;
    bool LDR_imm_fpsimd_2(Imm<2> size, Imm<1> opc_1, Imm<12> imm12, Reg Rn, Vec Vt) override;
    bool STUR_fpsimd(Imm<2> size, Imm<1> opc_1, Imm<9> imm9, Reg Rn, Vec Vt) override;
    bool LDUR_fpsimd(Imm<2> size, Imm<1> opc_1, Imm<9> imm9, Reg Rn, Vec Vt) override;

    // Loads and stores - Load/Store register (register offset)
    bool RegisterOffset(size_t scale, uint8_t shift, Imm<2> size, Imm<1> opc_1, Imm<1> opc_0, Reg Rm,
                        Imm<3> option, Reg Rn, Reg Rt);
    bool STRx_reg(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S, Reg Rn,
                  Reg Rt) override;
    bool LDRx_reg(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S, Reg Rn,
                  Reg Rt) override;

    bool SIMDOffset(size_t scale, uint8_t shift, Imm<1> opc_0, Reg Rm, Imm<3> option, Reg Rn, Vec Vt);
    bool STR_reg_fpsimd(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S, Reg Rn,
                        Vec Vt) override;
    bool LDR_reg_fpsimd(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S, Reg Rn,
                        Vec Vt) override;

private:
    IMemory& m_memory;
    std::span<uint64_t, 31> m_regs;
    std::span<VectorRegister, 32> m_fpsimd_regs;
    uint64_t& m_sp;
    const uint64_t& m_pc;
};

#if defined(__APPLE__)
std::optional<uint64_t> MatchAndExecuteOneInstruction(IMemory& memory, __darwin_mcontext64* context);
#else
std::optional<uint64_t> MatchAndExecuteOneInstruction(IMemory& memory, mcontext_t* context,
                                                 fpsimd_context* fpsimd_context);
#endif

} // namespace Core
