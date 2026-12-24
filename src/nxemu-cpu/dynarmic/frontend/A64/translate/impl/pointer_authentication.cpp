/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#include <mcl/bit/bit_field.hpp>

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64
{

// SCTLR_EL1.EnIA, EnIB, EnDA and EnDB are clear, so AddPAC and Auth return the pointer unchanged.
static bool LeavePointerUnchanged(TranslatorVisitor & v, bool Z, Reg Rn)
{
    if (!v.options.HasFeature(ArchFeature::PAuth))
    {
        return v.UnallocatedEncoding();
    }
    if (Z && Rn != Reg::R31)
    {
        return v.UnallocatedEncoding();
    }
    return true;
}

bool TranslatorVisitor::PACIA_1(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

bool TranslatorVisitor::PACIB_1(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

bool TranslatorVisitor::PACDA(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

bool TranslatorVisitor::PACDB(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

bool TranslatorVisitor::AUTIA_1(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

bool TranslatorVisitor::AUTIB_1(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

bool TranslatorVisitor::AUTDA(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

bool TranslatorVisitor::AUTDB(bool Z, Reg Rn, Reg)
{
    return LeavePointerUnchanged(*this, Z, Rn);
}

// Copies of the address range bit replace the pointer authentication code. With TCR_EL1.TBI
// clear, the code takes every bit above the address.
static void StripPointerAuthenticationCode(TranslatorVisitor & v, Reg reg)
{
    constexpr u8 address_range_bit = 55;
    const IR::U64 pac_field = v.ir.Imm64(~mcl::bit::ones<u64>(v.options.virtual_address_bits));

    const IR::U64 pointer = v.X(64, reg);
    const IR::U64 range_bit_at_top = v.ir.LogicalShiftLeft(pointer, v.ir.Imm8(63 - address_range_bit));
    const IR::U64 range_bit_copies = v.ir.ArithmeticShiftRight(range_bit_at_top, v.ir.Imm8(63));
    v.X(64, reg, v.ir.Or(v.ir.AndNot(pointer, pac_field), v.ir.And(range_bit_copies, pac_field)));
}

bool TranslatorVisitor::XPAC_1(bool, Reg Rd)
{
    if (!options.HasFeature(ArchFeature::PAuth))
    {
        return UnallocatedEncoding();
    }
    StripPointerAuthenticationCode(*this, Rd);
    return true;
}

// XPACLRI is a hint, so it is a NOP without FEAT_PAuth
bool TranslatorVisitor::XPAC_2()
{
    if (options.HasFeature(ArchFeature::PAuth))
    {
        StripPointerAuthenticationCode(*this, Reg::R30);
    }
    return true;
}

// An IMPLEMENTATION DEFINED generic authentication algorithm (FEAT_PACIMP) under a zero APGAKey.
bool TranslatorVisitor::PACGA(Reg Rm, Reg Rn, Reg Rd)
{
    if (!options.HasFeature(ArchFeature::PAuth))
    {
        return UnallocatedEncoding();
    }

    const IR::U64 modifier = Rm == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rm));
    const IR::U32 pointer_hash = ir.CRC32Castagnoli64(ir.Imm32(0), X(64, Rn));
    const IR::U32 pac = ir.CRC32Castagnoli64(pointer_hash, modifier);
    X(64, Rd, ir.Pack2x32To1x64(ir.Imm32(0), pac));
    return true;
}

bool TranslatorVisitor::LDRA(bool, bool S, Imm<9> imm9, bool W, Reg Rn, Reg Rt)
{
    if (!options.HasFeature(ArchFeature::PAuth))
    {
        return UnallocatedEncoding();
    }

    const bool wback = W;
    if (wback && Rn == Rt && Rn != Reg::R31)
    {
        return UnpredictableInstruction();
    }

    constexpr size_t scale = 3;
    const u64 offset = concatenate(Imm<1>{S}, imm9).SignExtend<u64>() << scale;

    const IR::U64 base = Rn == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rn));
    const IR::U64 address = ir.Add(base, ir.Imm64(offset));
    X(64, Rt, Mem(address, 8, IR::AccType::NORMAL));

    if (wback)
    {
        if (Rn == Reg::SP)
        {
            SP(64, address);
        }
        else
        {
            X(64, Rn, address);
        }
    }
    return true;
}

} // namespace Dynarmic::A64
