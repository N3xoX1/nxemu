/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64
{

// The IR atomics are sequentially consistent, which satisfies every acquire and release variant.

static IR::U64 BaseAddress(TranslatorVisitor & v, Reg Rn)
{
    return Rn == Reg::SP ? IR::U64(v.SP(64)) : IR::U64(v.X(64, Rn));
}

// TranslationOptions::atomics_as_exclusives: an exclusive load and store. When the store fails the instruction
// starts again: until it succeeds no register changes, so the guest can stop in between.

static IR::U64 LowBits(TranslatorVisitor& v, const IR::U64& value, size_t bits) {
    return bits == 64 ? value : IR::U64{v.ir.And(value, v.ir.Imm64((u64{1} << bits) - 1))};
}

static IR::UAny Narrow(TranslatorVisitor& v, const IR::U64& value, size_t bits) {
    switch (bits) {
    case 8:
        return v.ir.LeastSignificantByte(value);
    case 16:
        return v.ir.LeastSignificantHalf(value);
    case 32:
        return v.ir.LeastSignificantWord(value);
    default:
        return value;
    }
}

// mask has all its bits set or none
static IR::U64 Choose(TranslatorVisitor& v, const IR::U64& mask, const IR::U64& set, const IR::U64& clear) {
    return IR::U64{v.ir.Eor(clear, v.ir.And(v.ir.Eor(set, clear), mask))};
}

static void WriteOnSuccess(TranslatorVisitor& v, const IR::U32& status, Reg reg, const IR::U64& value) {
    if (reg == Reg::ZR) {
        return;
    }
    const IR::U64 failed{v.ir.Sub(v.ir.Imm64(0), v.ir.ZeroExtendToLong(status))};
    v.X(64, reg, Choose(v, failed, IR::U64{v.X(64, reg)}, value));
}

static bool RetryOnFailure(TranslatorVisitor& v, const IR::U32& status) {
    v.ir.SetCheckBit(v.ir.IsZero(status));
    v.ir.SetTerm(IR::Term::CheckBit{IR::Term::LinkBlock{v.ir.current_location->AdvancePC(4)}, IR::Term::LinkBlock{*v.ir.current_location}});
    return false;
}

// operation(old) gives the new value of memory, of which the low bits count
template<typename Operation>
static bool ExclusiveAtomic(TranslatorVisitor& v, size_t bits, Reg Rn, Reg Rt, Operation operation) {
    const IR::U64 address = BaseAddress(v, Rn);
    const IR::U64 old = v.ir.ZeroExtendToLong(IR::UAny{v.ExclusiveMem(address, bits / 8, IR::AccType::ORDERED)});
    const IR::U32 status = v.ExclusiveMem(address, bits / 8, IR::AccType::ORDERED, Narrow(v, operation(old), bits));
    WriteOnSuccess(v, status, Rt, old);
    return RetryOnFailure(v, status);
}

static IR::U64 Extend(TranslatorVisitor& v, const IR::U64& value, size_t bits, bool is_signed) {
    return is_signed && bits != 64 ? v.ir.SignExtendToLong(Narrow(v, value, bits)) : LowBits(v, value, bits);
}

// All its bits set if value is not zero
static IR::U64 NonZeroMask(TranslatorVisitor& v, const IR::U64& value) {
    return IR::U64{v.ir.ArithmeticShiftRight(v.ir.Or(value, v.ir.Sub(v.ir.Imm64(0), value)), v.ir.Imm8(63))};
}

static bool ExclusiveMemoryOperation(TranslatorVisitor& v, size_t bits, IR::AtomicOp op, Reg Rs, Reg Rn, Reg Rt) {
    return ExclusiveAtomic(v, bits, Rn, Rt, [&](const IR::U64& old) {
        const IR::U64 operand{v.X(64, Rs)};
        const auto extend = [&](const IR::U64& value, bool is_signed) { return Extend(v, value, bits, is_signed); };
        switch (op) {
        case IR::AtomicOp::Add:
            return IR::U64{v.ir.Add(old, operand)};
        case IR::AtomicOp::Clear:
            return IR::U64{v.ir.AndNot(old, operand)};
        case IR::AtomicOp::Eor:
            return IR::U64{v.ir.Eor(old, operand)};
        case IR::AtomicOp::Set:
            return IR::U64{v.ir.Or(old, operand)};
        case IR::AtomicOp::SignedMax:
            return IR::U64{v.ir.MaxSigned(extend(old, true), extend(operand, true))};
        case IR::AtomicOp::SignedMin:
            return IR::U64{v.ir.MinSigned(extend(old, true), extend(operand, true))};
        case IR::AtomicOp::UnsignedMax:
            return IR::U64{v.ir.MaxUnsigned(old, extend(operand, false))};
        case IR::AtomicOp::UnsignedMin:
            return IR::U64{v.ir.MinUnsigned(old, extend(operand, false))};
        case IR::AtomicOp::Swap:
            return operand;
        }
        UNREACHABLE();
    });
}

// When the comparison fails the old value is written back, which the architecture allows
static bool ExclusiveCompareAndSwap(TranslatorVisitor& v, size_t bits, Reg Rs, Reg Rn, Reg Rt) {
    return ExclusiveAtomic(v, bits, Rn, Rs, [&](const IR::U64& old) {
        const IR::U64 expected = LowBits(v, IR::U64{v.X(64, Rs)}, bits);
        return Choose(v, NonZeroMask(v, IR::U64{v.ir.Eor(old, expected)}), old, IR::U64{v.X(64, Rt)});
    });
}

static bool AtomicMemoryOperation(TranslatorVisitor & v, size_t size, IR::AtomicOp op, Reg Rs,
                                  Reg Rn, Reg Rt)
{
    if (!v.options.HasFeature(ArchFeature::LSE))
    {
        return v.UnallocatedEncoding();
    }

    const size_t datasize = 8 << size;
    const size_t regsize = datasize == 64 ? 64 : 32;

    if (v.options.atomics_as_exclusives)
    {
        return ExclusiveMemoryOperation(v, datasize, op, Rs, Rn, Rt);
    }

    const IR::U64 address = BaseAddress(v, Rn);
    const IR::UAny data = v.AtomicMem(address, datasize / 8, v.X(datasize, Rs), op);
    v.X(regsize, Rt, v.ZeroExtend(data, regsize));
    return true;
}

static bool CompareAndSwap(TranslatorVisitor & v, size_t size, Reg Rs, Reg Rn, Reg Rt)
{
    if (!v.options.HasFeature(ArchFeature::LSE))
    {
        return v.UnallocatedEncoding();
    }

    const size_t datasize = 8 << size;
    const size_t regsize = datasize == 64 ? 64 : 32;

    if (v.options.atomics_as_exclusives)
    {
        return ExclusiveCompareAndSwap(v, datasize, Rs, Rn, Rt);
    }

    const IR::U64 address = BaseAddress(v, Rn);
    const IR::UAny expected = v.X(datasize, Rs);
    const IR::UAny desired = v.X(datasize, Rt);
    const IR::UAnyU128 data = v.CompareAndSwapMem(address, datasize / 8, expected, desired);
    v.X(regsize, Rs, v.ZeroExtend(data, regsize));
    return true;
}

static bool LoadAcquireRCpc(TranslatorVisitor & v, size_t size, Reg Rn, Reg Rt)
{
    if (!v.options.HasFeature(ArchFeature::LRCPC))
    {
        return v.UnallocatedEncoding();
    }

    const size_t datasize = 8 << size;
    const size_t regsize = datasize == 64 ? 64 : 32;

    const IR::U64 address = BaseAddress(v, Rn);
    const IR::UAnyU128 data = v.Mem(address, datasize / 8, IR::AccType::ORDERED);
    v.X(regsize, Rt, v.ZeroExtend(data, regsize));
    return true;
}

static size_t WordOrDoubleword(bool sz)
{
    return sz ? 3 : 2;
}

bool TranslatorVisitor::CASP(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    if (!options.HasFeature(ArchFeature::LSE))
    {
        return UnallocatedEncoding();
    }
    if (static_cast<size_t>(Rs) % 2 != 0 || static_cast<size_t>(Rt) % 2 != 0)
    {
        return UnallocatedEncoding();
    }

    const size_t datasize = sz ? 64 : 32;
    const Reg Rs2 = Rs + 1;
    const Reg Rt2 = Rt + 1;

    const IR::U64 address = BaseAddress(*this, Rn);
    if (options.atomics_as_exclusives)
    {
        IR::U64 old_lo, old_hi;
        IR::U32 status;
        if (datasize == 64)
        {
            const IR::U128 old{ExclusiveMem(address, 16, IR::AccType::ORDERED)};
            old_lo = IR::U64{ir.VectorGetElement(64, old, 0)};
            old_hi = IR::U64{ir.VectorGetElement(64, old, 1)};
            const IR::U64 differs = NonZeroMask(*this, IR::U64{ir.Or(ir.Eor(old_lo, X(64, Rs)), ir.Eor(old_hi, X(64, Rs2)))});
            const IR::U64 lo = Choose(*this, differs, old_lo, IR::U64{X(64, Rt)});
            const IR::U64 hi = Choose(*this, differs, old_hi, IR::U64{X(64, Rt2)});
            status = ExclusiveMem(address, 16, IR::AccType::ORDERED, ir.Pack2x64To1x128(lo, hi));
        }
        else
        {
            const auto pair = [&](Reg lo, Reg hi) { return ir.Pack2x32To1x64(IR::U32{X(32, lo)}, IR::U32{X(32, hi)}); };
            const IR::U64 old{ExclusiveMem(address, 8, IR::AccType::ORDERED)};
            old_lo = LowBits(*this, old, 32);
            old_hi = IR::U64{ir.LogicalShiftRight(old, ir.Imm8(32))};
            const IR::U64 differs = NonZeroMask(*this, IR::U64{ir.Eor(old, pair(Rs, Rs2))});
            status = ExclusiveMem(address, 8, IR::AccType::ORDERED, Choose(*this, differs, old, pair(Rt, Rt2)));
        }
        WriteOnSuccess(*this, status, Rs, old_lo);
        WriteOnSuccess(*this, status, Rs2, old_hi);
        return RetryOnFailure(*this, status);
    }
    if (datasize == 64)
    {
        const IR::U128 expected = ir.Pack2x64To1x128(X(64, Rs), X(64, Rs2));
        const IR::U128 desired = ir.Pack2x64To1x128(X(64, Rt), X(64, Rt2));
        const IR::U128 data = ir.CompareAndSwapMemory128(address, expected, desired);
        X(64, Rs, ir.VectorGetElement(64, data, 0));
        X(64, Rs2, ir.VectorGetElement(64, data, 1));
    }
    else
    {
        const IR::U64 expected = ir.Pack2x32To1x64(X(32, Rs), X(32, Rs2));
        const IR::U64 desired = ir.Pack2x32To1x64(X(32, Rt), X(32, Rt2));
        const IR::U64 data = ir.CompareAndSwapMemory64(address, expected, desired);
        X(32, Rs, ir.LeastSignificantWord(data));
        X(32, Rs2, ir.MostSignificantWord(data).result);
    }
    return true;
}

bool TranslatorVisitor::CASB(bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    return CompareAndSwap(*this, 0, Rs, Rn, Rt);
}

bool TranslatorVisitor::CASH(bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    return CompareAndSwap(*this, 1, Rs, Rn, Rt);
}

bool TranslatorVisitor::CAS(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    return CompareAndSwap(*this, WordOrDoubleword(sz), Rs, Rn, Rt);
}

bool TranslatorVisitor::LDADDB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::Add, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDCLRB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::Clear, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDEORB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::Eor, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSETB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::Set, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSMAXB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::SignedMax, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSMINB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::SignedMin, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDUMAXB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::UnsignedMax, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDUMINB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::UnsignedMin, Rs, Rn, Rt);
}

bool TranslatorVisitor::SWPB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 0, IR::AtomicOp::Swap, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDAPRB(Reg Rn, Reg Rt)
{
    return LoadAcquireRCpc(*this, 0, Rn, Rt);
}

bool TranslatorVisitor::LDADDH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::Add, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDCLRH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::Clear, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDEORH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::Eor, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSETH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::Set, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSMAXH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::SignedMax, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSMINH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::SignedMin, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDUMAXH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::UnsignedMax, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDUMINH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::UnsignedMin, Rs, Rn, Rt);
}

bool TranslatorVisitor::SWPH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, 1, IR::AtomicOp::Swap, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDAPRH(Reg Rn, Reg Rt)
{
    return LoadAcquireRCpc(*this, 1, Rn, Rt);
}

bool TranslatorVisitor::LDADD(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), IR::AtomicOp::Add, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDCLR(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), IR::AtomicOp::Clear, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDEOR(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), IR::AtomicOp::Eor, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSET(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), IR::AtomicOp::Set, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSMAX(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), IR::AtomicOp::SignedMax, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDSMIN(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), IR::AtomicOp::SignedMin, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDUMAX(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    const IR::AtomicOp op = IR::AtomicOp::UnsignedMax;
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), op, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDUMIN(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    const IR::AtomicOp op = IR::AtomicOp::UnsignedMin;
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), op, Rs, Rn, Rt);
}

bool TranslatorVisitor::SWP(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return AtomicMemoryOperation(*this, WordOrDoubleword(sz), IR::AtomicOp::Swap, Rs, Rn, Rt);
}

bool TranslatorVisitor::LDAPR(bool sz, Reg Rn, Reg Rt)
{
    return LoadAcquireRCpc(*this, WordOrDoubleword(sz), Rn, Rt);
}

} // namespace Dynarmic::A64
