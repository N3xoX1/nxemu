// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2023 merryhime <https://mary.rs>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "interpreter_visitor.h"
#include <array>
#include <atomic>
#include <cstring>
#include "common/bit_cast.h"
#include "yuzu_common/logging/log.h"

namespace Core {

template <u32 BitSize>
u64 SignExtendToLong(u64 value) {
    u64 mask = 1ULL << (BitSize - 1);
    value &= (1ULL << BitSize) - 1;
    return (value ^ mask) - mask;
}

static u64 SignExtendToLong(u64 value, u64 bitsize) {
    switch (bitsize) {
    case 8:
        return SignExtendToLong<8>(value);
    case 16:
        return SignExtendToLong<16>(value);
    case 32:
        return SignExtendToLong<32>(value);
    default:
        return value;
    }
}

template <u64 BitSize>
u32 SignExtendToWord(u32 value) {
    u32 mask = 1ULL << (BitSize - 1);
    value &= (1ULL << BitSize) - 1;
    return (value ^ mask) - mask;
}

static u32 SignExtendToWord(u32 value, u64 bitsize) {
    switch (bitsize) {
    case 8:
        return SignExtendToWord<8>(value);
    case 16:
        return SignExtendToWord<16>(value);
    default:
        return value;
    }
}

static u64 SignExtend(u64 value, u64 bitsize, u64 regsize) {
    if (regsize == 64) {
        return SignExtendToLong(value, bitsize);
    } else {
        return SignExtendToWord(static_cast<u32>(value), bitsize);
    }
}

static u128 VectorGetElement(u128 value, u64 bitsize) {
    switch (bitsize) {
    case 8:
        return {value[0] & ((1ULL << 8) - 1), 0};
    case 16:
        return {value[0] & ((1ULL << 16) - 1), 0};
    case 32:
        return {value[0] & ((1ULL << 32) - 1), 0};
    case 64:
        return {value[0], 0};
    default:
        return value;
    }
}

u64 InterpreterVisitor::ExtendReg(size_t bitsize, Reg reg, Imm<3> option, u8 shift) {
    ASSERT(shift <= 4);
    ASSERT(bitsize == 32 || bitsize == 64);
    u64 val = this->GetReg(reg);
    size_t len;
    u64 extended;
    bool signed_extend;

    switch (option.ZeroExtend()) {
    case 0b000: { // UXTB
        val &= ((1ULL << 8) - 1);
        len = 8;
        signed_extend = false;
        break;
    }
    case 0b001: { // UXTH
        val &= ((1ULL << 16) - 1);
        len = 16;
        signed_extend = false;
        break;
    }
    case 0b010: { // UXTW
        val &= ((1ULL << 32) - 1);
        len = 32;
        signed_extend = false;
        break;
    }
    case 0b011: { // UXTX
        len = 64;
        signed_extend = false;
        break;
    }
    case 0b100: { // SXTB
        val &= ((1ULL << 8) - 1);
        len = 8;
        signed_extend = true;
        break;
    }
    case 0b101: { // SXTH
        val &= ((1ULL << 16) - 1);
        len = 16;
        signed_extend = true;
        break;
    }
    case 0b110: { // SXTW
        val &= ((1ULL << 32) - 1);
        len = 32;
        signed_extend = true;
        break;
    }
    case 0b111: { // SXTX
        len = 64;
        signed_extend = true;
        break;
    }
    default:
        UNREACHABLE();
    }

    if (len < bitsize && signed_extend) {
        extended = SignExtend(val, len, bitsize);
    } else {
        extended = val;
    }

    return extended << shift;
}

u128 InterpreterVisitor::GetVec(Vec v) {
    return m_fpsimd_regs[static_cast<u32>(v)];
}

u64 InterpreterVisitor::GetReg(Reg r) {
    // Register 31 is the zero register here: the stack pointer is only read through GetSp.
    return r == Reg::R31 ? 0 : m_regs[static_cast<u32>(r)];
}

u64 InterpreterVisitor::GetSp() {
    return m_sp;
}

u64 InterpreterVisitor::GetPc() {
    return m_pc;
}

void InterpreterVisitor::SetVec(Vec v, u128 value) {
    m_fpsimd_regs[static_cast<u32>(v)] = value;
}

void InterpreterVisitor::SetReg(Reg r, u64 value) {
    if (r != Reg::R31) {
        m_regs[static_cast<u32>(r)] = value;
    }
}

void InterpreterVisitor::SetSp(u64 value) {
    m_sp = value;
}

bool InterpreterVisitor::StructureMultiple(bool load, bool Q, bool wback, Reg Rm, Imm<4> opcode,
                                           Imm<2> size, Reg Rn, Vec Vt) {
    unsigned repeats{}, count{};
    switch (opcode.ZeroExtend()) {
    case 0:
        repeats = 1;
        count = 4;
        break;
    case 2:
        repeats = 4;
        count = 1;
        break;
    case 4:
        repeats = 1;
        count = 3;
        break;
    case 6:
        repeats = 3;
        count = 1;
        break;
    case 7:
        repeats = 1;
        count = 1;
        break;
    case 8:
        repeats = 1;
        count = 2;
        break;
    case 10:
        repeats = 2;
        count = 1;
        break;
    default:
        return false;
    }
    if (!Q && size == 3 && count != 1) {
        return false;
    }
    const unsigned bytes = Q ? 16 : 8;
    const unsigned element = 1U << size.ZeroExtend();
    const u64 address = Rn == Reg::SP ? GetSp() : GetReg(Rn);
    std::array<u128, 4> values{};
    const unsigned registers = repeats * count;
    for (unsigned r = 0; r < registers; ++r) {
        if (!load) {
            values[r] = GetVec(static_cast<Vec>((static_cast<unsigned>(Vt) + r) % 32));
        }
    }
    u64 offset{};
    for (unsigned r = 0; r < repeats; ++r) {
        for (unsigned e = 0; e < bytes / element; ++e) {
            for (unsigned n = 0; n < count; ++n) {
                auto* lane = reinterpret_cast<u8*>(&values[r + n]) + e * element;
                const bool ok = load ? m_memory.ReadBlock(address + offset, lane, element)
                                     : m_memory.WriteBlock(address + offset, lane, element);
                if (!ok) {
                    return false;
                }
                offset += element;
            }
        }
    }
    if (load) {
        for (unsigned r = 0; r < registers; ++r) {
            SetVec(static_cast<Vec>((static_cast<unsigned>(Vt) + r) % 32), values[r]);
        }
    }
    if (wback) {
        const u64 next = address + (Rm == Reg::R31 ? offset : GetReg(Rm));
        if (Rn == Reg::SP) {
            SetSp(next);
        } else {
            SetReg(Rn, next);
        }
    }
    return true;
}

bool InterpreterVisitor::StructureSingle(bool load, bool Q, bool wback, Reg Rm, unsigned count,
                                         Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn,
                                         Vec Vt, bool replicate) {
    unsigned scale = upper_opcode.ZeroExtend();
    unsigned index{};
    if (replicate) {
        if (!load || S || scale != 3) {
            return false;
        }
        scale = size.ZeroExtend();
    } else {
        switch (scale) {
        case 0:
            index = (unsigned(Q) << 3) | (unsigned(S) << 2) | size.ZeroExtend();
            break;
        case 1:
            if (size.Bit<0>()) {
                return false;
            }
            index = (unsigned(Q) << 2) | (unsigned(S) << 1) | unsigned(size.Bit<1>());
            break;
        case 2:
            if (size.Bit<1>()) {
                return false;
            }
            if (size.Bit<0>()) {
                if (S) {
                    return false;
                }
                scale = 3;
                index = unsigned(Q);
            } else {
                index = (unsigned(Q) << 1) | unsigned(S);
            }
            break;
        default:
            return false;
        }
    }
    const unsigned element = 1U << scale;
    const u64 address = Rn == Reg::SP ? GetSp() : GetReg(Rn);
    std::array<u128, 4> values{};
    for (unsigned n = 0; n < count; ++n) {
        const auto reg = static_cast<Vec>((static_cast<unsigned>(Vt) + n) % 32);
        values[n] = replicate ? u128{} : GetVec(reg);
        auto* lane = reinterpret_cast<u8*>(&values[n]) + index * element;
        const bool ok = load ? m_memory.ReadBlock(address + n * element, lane, element)
                             : m_memory.WriteBlock(address + n * element, lane, element);
        if (!ok) {
            return false;
        }
        if (replicate) {
            for (unsigned byte = element; byte < (Q ? 16U : 8U); byte += element) {
                std::memcpy(reinterpret_cast<u8*>(&values[n]) + byte, lane, element);
            }
        }
    }
    if (load) {
        for (unsigned n = 0; n < count; ++n) {
            SetVec(static_cast<Vec>((static_cast<unsigned>(Vt) + n) % 32), values[n]);
        }
    }
    if (wback) {
        const u64 next = address + (Rm == Reg::R31 ? count * element : GetReg(Rm));
        if (Rn == Reg::SP) {
            SetSp(next);
        } else {
            SetReg(Rn, next);
        }
    }
    return true;
}

bool InterpreterVisitor::STx_mult_1(bool Q, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureMultiple(false, Q, false, Reg::R31, opcode, size, Rn, Vt);
}

bool InterpreterVisitor::STx_mult_2(bool Q, Reg Rm, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureMultiple(false, Q, true, Rm, opcode, size, Rn, Vt);
}

bool InterpreterVisitor::ST1_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, false, Reg::R31, 1, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::ST1_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, true, Rm, 1, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::ST2_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, false, Reg::R31, 2, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::ST2_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, true, Rm, 2, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::ST3_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, false, Reg::R31, 3, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::ST3_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, true, Rm, 3, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::ST4_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, false, Reg::R31, 4, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::ST4_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(false, Q, true, Rm, 4, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LDx_mult_1(bool Q, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureMultiple(true, Q, false, Reg::R31, opcode, size, Rn, Vt);
}

bool InterpreterVisitor::LDx_mult_2(bool Q, Reg Rm, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureMultiple(true, Q, true, Rm, opcode, size, Rn, Vt);
}

bool InterpreterVisitor::LD1_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 1, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD1_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 1, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD1R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 1, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::LD1R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 1, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::LD2_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 2, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD2_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 2, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD2R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 2, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::LD2R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 2, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::LD3_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 3, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD3_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 3, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD3R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 3, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::LD3R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 3, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::LD4_sngl_1(bool Q, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 4, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD4_sngl_2(bool Q, Reg Rm, Imm<2> upper_opcode, bool S, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 4, upper_opcode, S, size, Rn, Vt);
}

bool InterpreterVisitor::LD4R_1(bool Q, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, false, Reg::R31, 4, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::LD4R_2(bool Q, Reg Rm, Imm<2> size, Reg Rn, Vec Vt) {
    return StructureSingle(true, Q, true, Rm, 4, Imm<2>{3}, false, size, Rn, Vt, true);
}

bool InterpreterVisitor::Ordered(size_t size, bool L, bool o0, Reg Rn, Reg Rt) {
    const auto memop = L ? MemOp::Load : MemOp::Store;
    const size_t elsize = 8 << size;
    const size_t datasize = elsize;

    // Operation
    const size_t dbytes = datasize / 8;

    u64 address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }

    switch (memop) {
    case MemOp::Store: {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        u64 value = this->GetReg(Rt);
        m_memory.WriteBlock(address, &value, dbytes);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        break;
    }
    case MemOp::Load: {
        u64 value = 0;
        m_memory.ReadBlock(address, &value, dbytes);
        this->SetReg(Rt, value);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        break;
    }
    default:
        UNREACHABLE();
    }

    return true;
}

bool InterpreterVisitor::STLLR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 0;
    return this->Ordered(size, L, o0, Rn, Rt);
}

bool InterpreterVisitor::STLR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 1;
    return this->Ordered(size, L, o0, Rn, Rt);
}

bool InterpreterVisitor::LDLAR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 0;
    return this->Ordered(size, L, o0, Rn, Rt);
}

bool InterpreterVisitor::LDAR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 1;
    return this->Ordered(size, L, o0, Rn, Rt);
}

namespace
{

// The typed reads ignore the top 16 address bits, as WriteExclusive does. ReadBlock refuses a
// tagged address, which would leave the compare-and-swap loops retrying forever.
template <typename T>
T ReadValue(IMemory & memory, u64 address)
{
    if constexpr (sizeof(T) == 1)
    {
        return memory.Read8(address);
    }
    else if constexpr (sizeof(T) == 2)
    {
        return memory.Read16(address);
    }
    else if constexpr (sizeof(T) == 4)
    {
        return memory.Read32(address);
    }
    else if constexpr (sizeof(T) == 8)
    {
        return memory.Read64(address);
    }
    else
    {
        return T{memory.Read64(address), memory.Read64(address + 8)};
    }
}

template <typename T>
bool CompareAndWrite(IMemory & memory, u64 address, T value, T expected)
{
    if constexpr (sizeof(T) == 1)
    {
        return memory.WriteExclusive8(address, value, expected);
    }
    else if constexpr (sizeof(T) == 2)
    {
        return memory.WriteExclusive16(address, value, expected);
    }
    else if constexpr (sizeof(T) == 4)
    {
        return memory.WriteExclusive32(address, value, expected);
    }
    else
    {
        return memory.WriteExclusive64(address, value, expected);
    }
}

constexpr u64 single_copy_atomic_block = 16;

template <typename T>
T ReadFromBlock(const u128 & block, size_t offset)
{
    T value{};
    std::memcpy(&value, reinterpret_cast<const u8 *>(block.data()) + offset, sizeof(T));
    return value;
}

template <typename T>
u128 WriteToBlock(u128 block, size_t offset, T value)
{
    std::memcpy(reinterpret_cast<u8 *>(block.data()) + offset, &value, sizeof(T));
    return block;
}

bool CompareAndWriteBlock(IMemory & memory, u64 block_address, const u128 & value,
                          const u128 & expected)
{
    return memory.WriteExclusive128(block_address, value[1], value[0], expected[1], expected[0]);
}

// Host atomics need aligned addresses. An unaligned access that FEAT_LSE2 allows stays inside one
// aligned 16-byte block, so a compare-and-swap of the whole block keeps it atomic.
template <typename T>
u64 AtomicMemoryOperationInBlock(IMemory & memory, u64 address, u64 operand,
                                 Dynarmic::IR::AtomicOp op)
{
    const u64 block_address = address - address % single_copy_atomic_block;
    const size_t offset = static_cast<size_t>(address - block_address);
    while (true)
    {
        const u128 old_block = ReadValue<u128>(memory, block_address);
        const T old_value = ReadFromBlock<T>(old_block, offset);
        const T new_value = Dynarmic::IR::ApplyAtomicOp(op, old_value, static_cast<T>(operand));
        if (CompareAndWriteBlock(memory, block_address, WriteToBlock(old_block, offset, new_value),
                                 old_block))
        {
            return old_value;
        }
    }
}

template <typename T>
u64 CompareAndSwapInBlock(IMemory & memory, u64 address, u64 expected, u64 desired)
{
    const u64 block_address = address - address % single_copy_atomic_block;
    const size_t offset = static_cast<size_t>(address - block_address);
    while (true)
    {
        const u128 old_block = ReadValue<u128>(memory, block_address);
        const T current = ReadFromBlock<T>(old_block, offset);
        // On a failed compare the block is written over itself, which proves memory held current
        const u128 new_block = current == static_cast<T>(expected)
                                   ? WriteToBlock(old_block, offset, static_cast<T>(desired))
                                   : old_block;
        if (CompareAndWriteBlock(memory, block_address, new_block, old_block))
        {
            return current;
        }
    }
}

template <typename T>
u64 AtomicMemoryOperationOfSize(IMemory & memory, u64 address, u64 operand,
                                Dynarmic::IR::AtomicOp op)
{
    if (address % sizeof(T) != 0)
    {
        return AtomicMemoryOperationInBlock<T>(memory, address, operand, op);
    }
    T old_value = ReadValue<T>(memory, address);
    while (true)
    {
        const T new_value = Dynarmic::IR::ApplyAtomicOp(op, old_value, static_cast<T>(operand));
        if (CompareAndWrite<T>(memory, address, new_value, old_value))
        {
            return old_value;
        }
        old_value = ReadValue<T>(memory, address);
    }
}

template <typename T>
u64 CompareAndSwapOfSize(IMemory & memory, u64 address, u64 expected, u64 desired)
{
    if (address % sizeof(T) != 0)
    {
        return CompareAndSwapInBlock<T>(memory, address, expected, desired);
    }
    const T expected_value = static_cast<T>(expected);
    while (true)
    {
        // Memory may be brought up to date only on a read, so the compare follows one
        const T current = ReadValue<T>(memory, address);
        if (current != expected_value)
        {
            return current;
        }
        if (CompareAndWrite<T>(memory, address, static_cast<T>(desired), expected_value))
        {
            return expected_value;
        }
    }
}

// A 16-byte read can tear: writing the value over itself proves memory held it.
u128 CompareAndSwap128(IMemory & memory, u64 address, u128 expected, u128 desired)
{
    while (true)
    {
        const u128 current = ReadValue<u128>(memory, address);
        if (current != expected)
        {
            if (CompareAndWriteBlock(memory, address, current, current))
            {
                return current;
            }
            continue;
        }
        if (CompareAndWriteBlock(memory, address, desired, expected))
        {
            return expected;
        }
    }
}

#if defined(__aarch64__)
// The native instruction authenticated with the host's data keys, so the retry does as well.
u64 AuthenticateDataAddressWithZeroModifier(u64 address, bool key_b)
{
    register u64 x16 asm("x16") = address;
    if (key_b)
    {
        asm volatile(".inst 0xDAC13FF0" : "+r"(x16)); // AUTDZB X16
    }
    else
    {
        asm volatile(".inst 0xDAC13BF0" : "+r"(x16)); // AUTDZA X16
    }
    return x16;
}
#endif

// FEAT_LSE2 allows an atomic unaligned inside an aligned 16-byte block. A refused instruction is
// skipped, not faulted, so only an access that faults on hardware may be refused.
bool AtomicAccessFitsBlock(u64 address, size_t bytes)
{
    return address % single_copy_atomic_block + bytes <= single_copy_atomic_block;
}

} // namespace

bool InterpreterVisitor::AtomicMemoryOperation(size_t size, Dynarmic::IR::AtomicOp op, Reg Rs,
                                               Reg Rn, Reg Rt)
{
    const u64 address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    const u64 operand = this->GetReg(Rs);
    if (!AtomicAccessFitsBlock(address, size_t{1} << size))
    {
        return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    u64 data = 0;
    switch (size)
    {
    case 0:
        data = AtomicMemoryOperationOfSize<u8>(m_memory, address, operand, op);
        break;
    case 1:
        data = AtomicMemoryOperationOfSize<u16>(m_memory, address, operand, op);
        break;
    case 2:
        data = AtomicMemoryOperationOfSize<u32>(m_memory, address, operand, op);
        break;
    default:
        data = AtomicMemoryOperationOfSize<u64>(m_memory, address, operand, op);
        break;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    this->SetReg(Rt, data);
    return true;
}

bool InterpreterVisitor::CompareAndSwap(size_t size, Reg Rs, Reg Rn, Reg Rt)
{
    const u64 address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    const u64 expected = this->GetReg(Rs);
    const u64 desired = this->GetReg(Rt);
    if (!AtomicAccessFitsBlock(address, size_t{1} << size))
    {
        return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    u64 data = 0;
    switch (size)
    {
    case 0:
        data = CompareAndSwapOfSize<u8>(m_memory, address, expected, desired);
        break;
    case 1:
        data = CompareAndSwapOfSize<u16>(m_memory, address, expected, desired);
        break;
    case 2:
        data = CompareAndSwapOfSize<u32>(m_memory, address, expected, desired);
        break;
    default:
        data = CompareAndSwapOfSize<u64>(m_memory, address, expected, desired);
        break;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    this->SetReg(Rs, data);
    return true;
}

bool InterpreterVisitor::LoadAcquireRCpc(size_t size, Reg Rn, Reg Rt)
{
    const u64 address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    u64 value = 0;
    switch (size)
    {
    case 0:
        value = ReadValue<u8>(m_memory, address);
        break;
    case 1:
        value = ReadValue<u16>(m_memory, address);
        break;
    case 2:
        value = ReadValue<u32>(m_memory, address);
        break;
    default:
        value = ReadValue<u64>(m_memory, address);
        break;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    this->SetReg(Rt, value);
    return true;
}

bool InterpreterVisitor::CASP(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    if (static_cast<u32>(Rs) % 2 != 0 || static_cast<u32>(Rt) % 2 != 0)
    {
        return false;
    }
    const Reg Rs2 = Rs + 1;
    const Reg Rt2 = Rt + 1;
    const u64 address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    if (!AtomicAccessFitsBlock(address, sz ? 16 : 8))
    {
        return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sz)
    {
        const u128 expected{this->GetReg(Rs), this->GetReg(Rs2)};
        const u128 desired{this->GetReg(Rt), this->GetReg(Rt2)};
        const u128 data = CompareAndSwap128(m_memory, address, expected, desired);
        this->SetReg(Rs, data[0]);
        this->SetReg(Rs2, data[1]);
    }
    else
    {
        const u64 expected = (this->GetReg(Rs2) << 32) | static_cast<u32>(this->GetReg(Rs));
        const u64 desired = (this->GetReg(Rt2) << 32) | static_cast<u32>(this->GetReg(Rt));
        const u64 data = CompareAndSwapOfSize<u64>(m_memory, address, expected, desired);
        this->SetReg(Rs, static_cast<u32>(data));
        this->SetReg(Rs2, data >> 32);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return true;
}

bool InterpreterVisitor::CASB(bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    return this->CompareAndSwap(0, Rs, Rn, Rt);
}

bool InterpreterVisitor::CASH(bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    return this->CompareAndSwap(1, Rs, Rn, Rt);
}

bool InterpreterVisitor::CAS(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    return this->CompareAndSwap(sz ? 3 : 2, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDADDB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::Add, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDCLRB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::Clear, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDEORB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::Eor, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSETB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::Set, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSMAXB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::SignedMax, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSMINB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::SignedMin, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDUMAXB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::UnsignedMax, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDUMINB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::UnsignedMin, Rs, Rn, Rt);
}

bool InterpreterVisitor::SWPB(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(0, Dynarmic::IR::AtomicOp::Swap, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDAPRB(Reg Rn, Reg Rt)
{
    return this->LoadAcquireRCpc(0, Rn, Rt);
}

bool InterpreterVisitor::LDADDH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::Add, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDCLRH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::Clear, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDEORH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::Eor, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSETH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::Set, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSMAXH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::SignedMax, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSMINH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::SignedMin, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDUMAXH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::UnsignedMax, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDUMINH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::UnsignedMin, Rs, Rn, Rt);
}

bool InterpreterVisitor::SWPH(bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(1, Dynarmic::IR::AtomicOp::Swap, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDAPRH(Reg Rn, Reg Rt)
{
    return this->LoadAcquireRCpc(1, Rn, Rt);
}

bool InterpreterVisitor::LDADD(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::Add, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDCLR(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::Clear, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDEOR(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::Eor, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSET(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::Set, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSMAX(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::SignedMax, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDSMIN(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::SignedMin, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDUMAX(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::UnsignedMax, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDUMIN(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::UnsignedMin, Rs, Rn, Rt);
}

bool InterpreterVisitor::SWP(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt)
{
    return this->AtomicMemoryOperation(sz ? 3 : 2, Dynarmic::IR::AtomicOp::Swap, Rs, Rn, Rt);
}

bool InterpreterVisitor::LDAPR(bool sz, Reg Rn, Reg Rt)
{
    return this->LoadAcquireRCpc(sz ? 3 : 2, Rn, Rt);
}

bool InterpreterVisitor::LDRA(bool M, bool S, Imm<9> imm9, bool W, Reg Rn, Reg Rt)
{
#if defined(__aarch64__)
    const bool wback = W;
    if (wback && Rn == Rt && Rn != Reg::R31)
    {
        return false;
    }

    constexpr size_t scale = 3;
    const u64 offset = Dynarmic::concatenate(Imm<1>{S}, imm9).SignExtend<u64>() << scale;
    const u64 base = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    const u64 address = AuthenticateDataAddressWithZeroModifier(base, M) + offset;

    u64 data = 0;
    m_memory.ReadBlock(address, &data, sizeof(data));
    this->SetReg(Rt, data);

    if (wback)
    {
        if (Rn == Reg::SP)
        {
            this->SetSp(address);
        }
        else
        {
            this->SetReg(Rn, address);
        }
    }
    return true;
#else
    return false;
#endif
}

bool InterpreterVisitor::LDR_lit_gen(bool opc_0, Imm<19> imm19, Reg Rt) {
    const size_t size = opc_0 == 0 ? 4 : 8;
    const s64 offset = Dynarmic::concatenate(imm19, Imm<2>{0}).SignExtend<s64>();
    const u64 address = this->GetPc() + offset;

    u64 data = 0;
    m_memory.ReadBlock(address, &data, size);

    this->SetReg(Rt, data);
    return true;
}

bool InterpreterVisitor::LDR_lit_fpsimd(Imm<2> opc, Imm<19> imm19, Vec Vt) {
    if (opc == 0b11) {
        // Unallocated encoding
        return false;
    }

    // Size in bytes
    const u64 size = 4 << opc.ZeroExtend();
    const u64 offset = imm19.SignExtend<u64>() << 2;
    const u64 address = this->GetPc() + offset;

    u128 data{};
    m_memory.ReadBlock(address, &data, size);
    this->SetVec(Vt, data);
    return true;
}

bool InterpreterVisitor::DC_ZVA(Reg Rt) {
    // Switch / Apple Silicon DCZID_EL0 block size is 64 bytes (4 << 4). Query hardware
    // on AArch64 when available so block size always matches what the guest observed.
    size_t block_size = 64;
#if defined(__aarch64__)
    u64 dczid = 0;
    asm volatile("mrs %0, dczid_el0" : "=r"(dczid));
    if ((dczid & 0x10) == 0) {
        block_size = size_t{4} << (dczid & 0xf);
    }
#endif
    const u64 addr = this->GetReg(Rt) & ~(static_cast<u64>(block_size) - 1);
    std::array<u8, 256> zeros{};
    for (size_t done = 0; done < block_size;) {
        const size_t chunk = std::min(block_size - done, zeros.size());
        m_memory.WriteBlock(addr + done, zeros.data(), chunk);
        done += chunk;
    }
    return true;
}

bool InterpreterVisitor::STNP_LDNP_gen(Imm<1> upper_opc, Imm<1> L, Imm<7> imm7, Reg Rt2, Reg Rn,
                                       Reg Rt) {
    return this->STP_LDP_gen(Imm<2>{upper_opc.ZeroExtend() << 1}, true, false, L, imm7, Rt2, Rn,
                             Rt);
}

bool InterpreterVisitor::STNP_LDNP_fpsimd(Imm<2> opc, Imm<1> L, Imm<7> imm7, Vec Vt2, Reg Rn,
                                          Vec Vt) {
    return this->STP_LDP_fpsimd(opc, true, false, L, imm7, Vt2, Rn, Vt);
}

bool InterpreterVisitor::STP_LDP_gen(Imm<2> opc, bool not_postindex, bool wback, Imm<1> L,
                                     Imm<7> imm7, Reg Rt2, Reg Rn, Reg Rt) {
    if ((L == 0 && opc.Bit<0>() == 1) || opc == 0b11) {
        // Unallocated encoding
        return false;
    }

    const auto memop = L == 1 ? MemOp::Load : MemOp::Store;
    if (memop == MemOp::Load && wback && (Rt == Rn || Rt2 == Rn) && Rn != Reg::R31) {
        // Unpredictable instruction
        return false;
    }
    if (memop == MemOp::Store && wback && (Rt == Rn || Rt2 == Rn) && Rn != Reg::R31) {
        // Unpredictable instruction
        return false;
    }
    if (memop == MemOp::Load && Rt == Rt2) {
        // Unpredictable instruction
        return false;
    }

    u64 address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }

    const bool postindex = !not_postindex;
    const bool signed_ = opc.Bit<0>() != 0;
    const size_t scale = 2 + opc.Bit<1>();
    const size_t datasize = 8 << scale;
    const u64 offset = imm7.SignExtend<u64>() << scale;

    if (!postindex) {
        address += offset;
    }

    const size_t dbytes = datasize / 8;
    switch (memop) {
    case MemOp::Store: {
        u64 data1 = this->GetReg(Rt);
        u64 data2 = this->GetReg(Rt2);
        m_memory.WriteBlock(address, &data1, dbytes);
        m_memory.WriteBlock(address + dbytes, &data2, dbytes);
        break;
    }
    case MemOp::Load: {
        u64 data1 = 0, data2 = 0;
        m_memory.ReadBlock(address, &data1, dbytes);
        m_memory.ReadBlock(address + dbytes, &data2, dbytes);
        if (signed_) {
            this->SetReg(Rt, SignExtend(data1, datasize, 64));
            this->SetReg(Rt2, SignExtend(data2, datasize, 64));
        } else {
            this->SetReg(Rt, data1);
            this->SetReg(Rt2, data2);
        }
        break;
    }
    default:
        UNREACHABLE();
    }

    if (wback) {
        if (postindex) {
            address += offset;
        }

        if (Rn == Reg::SP) {
            this->SetSp(address);
        } else {
            this->SetReg(Rn, address);
        }
    }

    return true;
}

bool InterpreterVisitor::STP_LDP_fpsimd(Imm<2> opc, bool not_postindex, bool wback, Imm<1> L,
                                        Imm<7> imm7, Vec Vt2, Reg Rn, Vec Vt) {
    if (opc == 0b11) {
        // Unallocated encoding
        return false;
    }

    const auto memop = L == 1 ? MemOp::Load : MemOp::Store;
    if (memop == MemOp::Load && Vt == Vt2) {
        // Unpredictable instruction
        return false;
    }

    u64 address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }

    const bool postindex = !not_postindex;
    const size_t scale = 2 + opc.ZeroExtend<size_t>();
    const size_t datasize = 8 << scale;
    const u64 offset = imm7.SignExtend<u64>() << scale;
    const size_t dbytes = datasize / 8;

    if (!postindex) {
        address += offset;
    }

    switch (memop) {
    case MemOp::Store: {
        u128 data1 = VectorGetElement(this->GetVec(Vt), datasize);
        u128 data2 = VectorGetElement(this->GetVec(Vt2), datasize);
        m_memory.WriteBlock(address, &data1, dbytes);
        m_memory.WriteBlock(address + dbytes, &data2, dbytes);
        break;
    }
    case MemOp::Load: {
        u128 data1{}, data2{};
        m_memory.ReadBlock(address, &data1, dbytes);
        m_memory.ReadBlock(address + dbytes, &data2, dbytes);
        this->SetVec(Vt, data1);
        this->SetVec(Vt2, data2);
        break;
    }
    default:
        UNREACHABLE();
    }

    if (wback) {
        if (postindex) {
            address += offset;
        }

        if (Rn == Reg::SP) {
            this->SetSp(address);
        } else {
            this->SetReg(Rn, address);
        }
    }

    return true;
}

bool InterpreterVisitor::RegisterImmediate(bool wback, bool postindex, size_t scale, u64 offset,
                                           Imm<2> size, Imm<2> opc, Reg Rn, Reg Rt) {
    MemOp memop;
    bool signed_ = false;
    size_t regsize = 0;

    if (opc.Bit<1>() == 0) {
        memop = opc.Bit<0>() ? MemOp::Load : MemOp::Store;
        regsize = size == 0b11 ? 64 : 32;
        signed_ = false;
    } else if (size == 0b11) {
        memop = MemOp::Prefetch;
        ASSERT(!opc.Bit<0>());
    } else {
        memop = MemOp::Load;
        ASSERT(!(size == 0b10 && opc.Bit<0>() == 1));
        regsize = opc.Bit<0>() ? 32 : 64;
        signed_ = true;
    }

    if (memop == MemOp::Load && wback && Rn == Rt && Rn != Reg::R31) {
        // Unpredictable instruction
        return false;
    }
    if (memop == MemOp::Store && wback && Rn == Rt && Rn != Reg::R31) {
        // Unpredictable instruction
        return false;
    }

    u64 address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }
    if (!postindex) {
        address += offset;
    }

    const size_t datasize = 8 << scale;
    switch (memop) {
    case MemOp::Store: {
        u64 data = this->GetReg(Rt);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        u64 data = 0;
        m_memory.ReadBlock(address, &data, datasize / 8);
        if (signed_) {
            this->SetReg(Rt, SignExtend(data, datasize, regsize));
        } else {
            this->SetReg(Rt, data);
        }
        break;
    }
    case MemOp::Prefetch:
        // this->Prefetch(address, Rt)
        break;
    }

    if (wback) {
        if (postindex) {
            address += offset;
        }

        if (Rn == Reg::SP) {
            this->SetSp(address);
        } else {
            this->SetReg(Rn, address);
        }
    }

    return true;
}

bool InterpreterVisitor::STRx_LDRx_imm_1(Imm<2> size, Imm<2> opc, Imm<9> imm9, bool not_postindex,
                                         Reg Rn, Reg Rt) {
    const bool wback = true;
    const bool postindex = !not_postindex;
    const size_t scale = size.ZeroExtend<size_t>();
    const u64 offset = imm9.SignExtend<u64>();

    return this->RegisterImmediate(wback, postindex, scale, offset, size, opc, Rn, Rt);
}

bool InterpreterVisitor::STRx_LDRx_imm_2(Imm<2> size, Imm<2> opc, Imm<12> imm12, Reg Rn, Reg Rt) {
    const bool wback = false;
    const bool postindex = false;
    const size_t scale = size.ZeroExtend<size_t>();
    const u64 offset = imm12.ZeroExtend<u64>() << scale;

    return this->RegisterImmediate(wback, postindex, scale, offset, size, opc, Rn, Rt);
}

bool InterpreterVisitor::STURx_LDURx(Imm<2> size, Imm<2> opc, Imm<9> imm9, Reg Rn, Reg Rt) {
    const bool wback = false;
    const bool postindex = false;
    const size_t scale = size.ZeroExtend<size_t>();
    const u64 offset = imm9.SignExtend<u64>();

    return this->RegisterImmediate(wback, postindex, scale, offset, size, opc, Rn, Rt);
}

bool InterpreterVisitor::SIMDImmediate(bool wback, bool postindex, size_t scale, u64 offset,
                                       MemOp memop, Reg Rn, Vec Vt) {
    const size_t datasize = 8 << scale;

    u64 address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }

    if (!postindex) {
        address += offset;
    }

    switch (memop) {
    case MemOp::Store: {
        u128 data = VectorGetElement(this->GetVec(Vt), datasize);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        u128 data{};
        m_memory.ReadBlock(address, &data, datasize / 8);
        this->SetVec(Vt, data);
        break;
    }
    default:
        UNREACHABLE();
    }

    if (wback) {
        if (postindex) {
            address += offset;
        }

        if (Rn == Reg::SP) {
            this->SetSp(address);
        } else {
            this->SetReg(Rn, address);
        }
    }

    return true;
}

bool InterpreterVisitor::STR_imm_fpsimd_1(Imm<2> size, Imm<1> opc_1, Imm<9> imm9,
                                          bool not_postindex, Reg Rn, Vec Vt) {
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }

    const bool wback = true;
    const bool postindex = !not_postindex;
    const u64 offset = imm9.SignExtend<u64>();

    return this->SIMDImmediate(wback, postindex, scale, offset, MemOp::Store, Rn, Vt);
}

bool InterpreterVisitor::STR_imm_fpsimd_2(Imm<2> size, Imm<1> opc_1, Imm<12> imm12, Reg Rn,
                                          Vec Vt) {
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }

    const bool wback = false;
    const bool postindex = false;
    const u64 offset = imm12.ZeroExtend<u64>() << scale;

    return this->SIMDImmediate(wback, postindex, scale, offset, MemOp::Store, Rn, Vt);
}

bool InterpreterVisitor::LDR_imm_fpsimd_1(Imm<2> size, Imm<1> opc_1, Imm<9> imm9,
                                          bool not_postindex, Reg Rn, Vec Vt) {
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }

    const bool wback = true;
    const bool postindex = !not_postindex;
    const u64 offset = imm9.SignExtend<u64>();

    return this->SIMDImmediate(wback, postindex, scale, offset, MemOp::Load, Rn, Vt);
}

bool InterpreterVisitor::LDR_imm_fpsimd_2(Imm<2> size, Imm<1> opc_1, Imm<12> imm12, Reg Rn,
                                          Vec Vt) {
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }

    const bool wback = false;
    const bool postindex = false;
    const u64 offset = imm12.ZeroExtend<u64>() << scale;

    return this->SIMDImmediate(wback, postindex, scale, offset, MemOp::Load, Rn, Vt);
}

bool InterpreterVisitor::STUR_fpsimd(Imm<2> size, Imm<1> opc_1, Imm<9> imm9, Reg Rn, Vec Vt) {
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }

    const bool wback = false;
    const bool postindex = false;
    const u64 offset = imm9.SignExtend<u64>();

    return this->SIMDImmediate(wback, postindex, scale, offset, MemOp::Store, Rn, Vt);
}

bool InterpreterVisitor::LDUR_fpsimd(Imm<2> size, Imm<1> opc_1, Imm<9> imm9, Reg Rn, Vec Vt) {
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }

    const bool wback = false;
    const bool postindex = false;
    const u64 offset = imm9.SignExtend<u64>();

    return this->SIMDImmediate(wback, postindex, scale, offset, MemOp::Load, Rn, Vt);
}

bool InterpreterVisitor::RegisterOffset(size_t scale, u8 shift, Imm<2> size, Imm<1> opc_1,
                                        Imm<1> opc_0, Reg Rm, Imm<3> option, Reg Rn, Reg Rt) {
    MemOp memop;
    size_t regsize = 64;
    bool signed_ = false;

    if (opc_1 == 0) {
        memop = opc_0 == 1 ? MemOp::Load : MemOp::Store;
        regsize = size == 0b11 ? 64 : 32;
        signed_ = false;
    } else if (size == 0b11) {
        memop = MemOp::Prefetch;
        if (opc_0 == 1) {
            // Unallocated encoding
            return false;
        }
    } else {
        memop = MemOp::Load;
        if (size == 0b10 && opc_0 == 1) {
            // Unallocated encoding
            return false;
        }
        regsize = opc_0 == 1 ? 32 : 64;
        signed_ = true;
    }

    const size_t datasize = 8 << scale;

    // Operation
    const u64 offset = this->ExtendReg(64, Rm, option, shift);

    u64 address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }
    address += offset;

    switch (memop) {
    case MemOp::Store: {
        u64 data = this->GetReg(Rt);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        u64 data = 0;
        m_memory.ReadBlock(address, &data, datasize / 8);
        if (signed_) {
            this->SetReg(Rt, SignExtend(data, datasize, regsize));
        } else {
            this->SetReg(Rt, data);
        }
        break;
    }
    case MemOp::Prefetch:
        break;
    }

    return true;
}

bool InterpreterVisitor::STRx_reg(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S, Reg Rn,
                                  Reg Rt) {
    const Imm<1> opc_0{0};
    const size_t scale = size.ZeroExtend<size_t>();
    const u8 shift = S ? static_cast<u8>(scale) : 0;
    if (!option.Bit<1>()) {
        // Unallocated encoding
        return false;
    }
    return this->RegisterOffset(scale, shift, size, opc_1, opc_0, Rm, option, Rn, Rt);
}

bool InterpreterVisitor::LDRx_reg(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S, Reg Rn,
                                  Reg Rt) {
    const Imm<1> opc_0{1};
    const size_t scale = size.ZeroExtend<size_t>();
    const u8 shift = S ? static_cast<u8>(scale) : 0;
    if (!option.Bit<1>()) {
        // Unallocated encoding
        return false;
    }
    return this->RegisterOffset(scale, shift, size, opc_1, opc_0, Rm, option, Rn, Rt);
}

bool InterpreterVisitor::SIMDOffset(size_t scale, u8 shift, Imm<1> opc_0, Reg Rm, Imm<3> option,
                                    Reg Rn, Vec Vt) {
    const auto memop = opc_0 == 1 ? MemOp::Load : MemOp::Store;
    const size_t datasize = 8 << scale;

    // Operation
    const u64 offset = this->ExtendReg(64, Rm, option, shift);

    u64 address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }
    address += offset;

    switch (memop) {
    case MemOp::Store: {
        u128 data = VectorGetElement(this->GetVec(Vt), datasize);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        u128 data{};
        m_memory.ReadBlock(address, &data, datasize / 8);
        this->SetVec(Vt, data);
        break;
    }
    default:
        UNREACHABLE();
    }

    return true;
}

bool InterpreterVisitor::STR_reg_fpsimd(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S,
                                        Reg Rn, Vec Vt) {
    const Imm<1> opc_0{0};
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }
    const u8 shift = S ? static_cast<u8>(scale) : 0;
    if (!option.Bit<1>()) {
        // Unallocated encoding
        return false;
    }
    return this->SIMDOffset(scale, shift, opc_0, Rm, option, Rn, Vt);
}

bool InterpreterVisitor::LDR_reg_fpsimd(Imm<2> size, Imm<1> opc_1, Reg Rm, Imm<3> option, bool S,
                                        Reg Rn, Vec Vt) {
    const Imm<1> opc_0{1};
    const size_t scale = Dynarmic::concatenate(opc_1, size).ZeroExtend<size_t>();
    if (scale > 4) {
        // Unallocated encoding
        return false;
    }
    const u8 shift = S ? static_cast<u8>(scale) : 0;
    if (!option.Bit<1>()) {
        // Unallocated encoding
        return false;
    }
    return this->SIMDOffset(scale, shift, opc_0, Rm, option, Rn, Vt);
}

#if defined(__APPLE__)
std::optional<u64> MatchAndExecuteOneInstruction(IMemory& memory, __darwin_mcontext64* context) {
    // Construct the interpreter. x0-x28, fp and lr are contiguous in the Darwin thread state.
    static_assert(offsetof(__darwin_arm_thread_state64, __fp) ==
                  offsetof(__darwin_arm_thread_state64, __x) + 29 * sizeof(u64));
    static_assert(offsetof(__darwin_arm_thread_state64, __lr) ==
                  offsetof(__darwin_arm_thread_state64, __x) + 30 * sizeof(u64));
    std::span<u64, 31> regs(reinterpret_cast<u64*>(context->__ss.__x), 31);
    std::span<u128, 32> vregs(reinterpret_cast<u128*>(context->__ns.__v), 32);
    u64& sp = *reinterpret_cast<u64*>(&context->__ss.__sp);
    const u64& pc = *reinterpret_cast<u64*>(&context->__ss.__pc);
#else
std::optional<u64> MatchAndExecuteOneInstruction(IMemory& memory, mcontext_t* context,
                                                 fpsimd_context* fpsimd_context) {
    // Construct the interpreter.
    std::span<u64, 31> regs(reinterpret_cast<u64*>(context->regs), 31);
    std::span<u128, 32> vregs(reinterpret_cast<u128*>(fpsimd_context->vregs), 32);
    u64& sp = *reinterpret_cast<u64*>(&context->sp);
    const u64& pc = *reinterpret_cast<u64*>(&context->pc);
#endif

    InterpreterVisitor visitor(memory, regs, vregs, sp, pc);

    // Read the instruction at the program counter.
    u32 instruction = memory.Read32(pc);
    bool was_executed = false;

    // Interpret the instruction.
    if (auto decoder = Dynarmic::A64::Decode<VisitorBase>(instruction)) {
        was_executed = decoder->get().call(visitor, instruction);
    } else {
        LOG_ERROR(Core_ARM, "Unallocated encoding: {:#x}", instruction);
    }

    if (was_executed) {
        return pc + 4;
    }

    return std::nullopt;
}

} // namespace Core
