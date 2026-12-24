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

static bool AtomicMemoryOperation(TranslatorVisitor & v, size_t size, IR::AtomicOp op, Reg Rs,
                                  Reg Rn, Reg Rt)
{
    if (!v.options.HasFeature(ArchFeature::LSE))
    {
        return v.UnallocatedEncoding();
    }

    const size_t datasize = 8 << size;
    const size_t regsize = datasize == 64 ? 64 : 32;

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
