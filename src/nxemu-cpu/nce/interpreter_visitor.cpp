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

template <uint32_t BitSize>
uint64_t SignExtendToLong(uint64_t value) {
    uint64_t mask = 1ULL << (BitSize - 1);
    value &= (1ULL << BitSize) - 1;
    return (value ^ mask) - mask;
}

static uint64_t SignExtendToLong(uint64_t value, uint64_t bitsize) {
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

template <uint64_t BitSize>
uint32_t SignExtendToWord(uint32_t value) {
    uint32_t mask = 1ULL << (BitSize - 1);
    value &= (1ULL << BitSize) - 1;
    return (value ^ mask) - mask;
}

static uint32_t SignExtendToWord(uint32_t value, uint64_t bitsize) {
    switch (bitsize) {
    case 8:
        return SignExtendToWord<8>(value);
    case 16:
        return SignExtendToWord<16>(value);
    default:
        return value;
    }
}

static uint64_t SignExtend(uint64_t value, uint64_t bitsize, uint64_t regsize) {
    if (regsize == 64) {
        return SignExtendToLong(value, bitsize);
    } else {
        return SignExtendToWord(static_cast<uint32_t>(value), bitsize);
    }
}

static VectorRegister VectorGetElement(VectorRegister value, uint64_t bitsize) {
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

uint64_t InterpreterVisitor::ExtendReg(size_t bitsize, Reg reg, Imm<3> option, uint8_t shift) {
    ASSERT(shift <= 4);
    ASSERT(bitsize == 32 || bitsize == 64);
    uint64_t val = this->GetReg(reg);
    size_t len;
    uint64_t extended;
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

VectorRegister InterpreterVisitor::GetVec(Vec v) {
    return m_fpsimd_regs[static_cast<uint32_t>(v)];
}

uint64_t InterpreterVisitor::GetReg(Reg r) {
    // Register 31 is the zero register here: the stack pointer is only read through GetSp.
    return r == Reg::R31 ? 0 : m_regs[static_cast<uint32_t>(r)];
}

uint64_t InterpreterVisitor::GetSp() {
    return m_sp;
}

uint64_t InterpreterVisitor::GetPc() {
    return m_pc;
}

void InterpreterVisitor::SetVec(Vec v, VectorRegister value) {
    m_fpsimd_regs[static_cast<uint32_t>(v)] = value;
}

void InterpreterVisitor::SetReg(Reg r, uint64_t value) {
    if (r != Reg::R31) {
        m_regs[static_cast<uint32_t>(r)] = value;
    }
}

void InterpreterVisitor::SetSp(uint64_t value) {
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
    const uint64_t address = Rn == Reg::SP ? GetSp() : GetReg(Rn);
    std::array<VectorRegister, 4> values{};
    const unsigned registers = repeats * count;
    for (unsigned r = 0; r < registers; ++r) {
        if (!load) {
            values[r] = GetVec(static_cast<Vec>((static_cast<unsigned>(Vt) + r) % 32));
        }
    }
    uint64_t offset{};
    for (unsigned r = 0; r < repeats; ++r) {
        for (unsigned e = 0; e < bytes / element; ++e) {
            for (unsigned n = 0; n < count; ++n) {
                uint8_t* lane = reinterpret_cast<uint8_t*>(&values[r + n]) + e * element;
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
        const uint64_t next = address + (Rm == Reg::R31 ? offset : GetReg(Rm));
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
    const uint64_t address = Rn == Reg::SP ? GetSp() : GetReg(Rn);
    std::array<VectorRegister, 4> values{};
    for (unsigned n = 0; n < count; ++n) {
        const auto reg = static_cast<Vec>((static_cast<unsigned>(Vt) + n) % 32);
        values[n] = replicate ? VectorRegister{} : GetVec(reg);
        uint8_t* lane = reinterpret_cast<uint8_t*>(&values[n]) + index * element;
        const bool ok = load ? m_memory.ReadBlock(address + n * element, lane, element)
                             : m_memory.WriteBlock(address + n * element, lane, element);
        if (!ok) {
            return false;
        }
        if (replicate) {
            for (unsigned byte = element; byte < (Q ? 16U : 8U); byte += element) {
                std::memcpy(reinterpret_cast<uint8_t*>(&values[n]) + byte, lane, element);
            }
        }
    }
    if (load) {
        for (unsigned n = 0; n < count; ++n) {
            SetVec(static_cast<Vec>((static_cast<unsigned>(Vt) + n) % 32), values[n]);
        }
    }
    if (wback) {
        const uint64_t next = address + (Rm == Reg::R31 ? count * element : GetReg(Rm));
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

    uint64_t address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }

    switch (memop) {
    case MemOp::Store: {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        uint64_t value = this->GetReg(Rt);
        m_memory.WriteBlock(address, &value, dbytes);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        break;
    }
    case MemOp::Load: {
        uint64_t value = 0;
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
T ReadValue(IMemory & memory, uint64_t address)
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
bool CompareAndWrite(IMemory & memory, uint64_t address, T value, T expected)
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

constexpr uint64_t single_copy_atomic_block = 16;

template <typename T>
T ReadFromBlock(const std::array<uint64_t, 2> & block, size_t offset)
{
    T value{};
    std::memcpy(&value, reinterpret_cast<const uint8_t *>(block.data()) + offset, sizeof(T));
    return value;
}

template <typename T>
std::array<uint64_t, 2> WriteToBlock(std::array<uint64_t, 2> block, size_t offset, T value)
{
    std::memcpy(reinterpret_cast<uint8_t *>(block.data()) + offset, &value, sizeof(T));
    return block;
}

bool CompareAndWriteBlock(IMemory & memory, uint64_t block_address, const std::array<uint64_t, 2> & value,
                          const std::array<uint64_t, 2> & expected)
{
    return memory.WriteExclusive128(block_address, value[1], value[0], expected[1], expected[0]);
}

// Host atomics need aligned addresses. An unaligned access that FEAT_LSE2 allows stays inside one
// aligned 16-byte block, so a compare-and-swap of the whole block keeps it atomic.
template <typename T>
uint64_t AtomicMemoryOperationInBlock(IMemory & memory, uint64_t address, uint64_t operand,
                                 Dynarmic::IR::AtomicOp op)
{
    const uint64_t block_address = address - address % single_copy_atomic_block;
    const size_t offset = static_cast<size_t>(address - block_address);
    while (true)
    {
        const std::array<uint64_t, 2> old_block = ReadValue<std::array<uint64_t, 2>>(memory, block_address);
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
uint64_t CompareAndSwapInBlock(IMemory & memory, uint64_t address, uint64_t expected, uint64_t desired)
{
    const uint64_t block_address = address - address % single_copy_atomic_block;
    const size_t offset = static_cast<size_t>(address - block_address);
    while (true)
    {
        const std::array<uint64_t, 2> old_block = ReadValue<std::array<uint64_t, 2>>(memory, block_address);
        const T current = ReadFromBlock<T>(old_block, offset);
        // On a failed compare the block is written over itself, which proves memory held current
        const std::array<uint64_t, 2> new_block = current == static_cast<T>(expected)
                                   ? WriteToBlock(old_block, offset, static_cast<T>(desired))
                                   : old_block;
        if (CompareAndWriteBlock(memory, block_address, new_block, old_block))
        {
            return current;
        }
    }
}

template <typename T>
uint64_t AtomicMemoryOperationOfSize(IMemory & memory, uint64_t address, uint64_t operand,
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
uint64_t CompareAndSwapOfSize(IMemory & memory, uint64_t address, uint64_t expected, uint64_t desired)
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
std::array<uint64_t, 2> CompareAndSwap128(IMemory & memory, uint64_t address, std::array<uint64_t, 2> expected, std::array<uint64_t, 2> desired)
{
    while (true)
    {
        const std::array<uint64_t, 2> current = ReadValue<std::array<uint64_t, 2>>(memory, address);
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
uint64_t AuthenticateDataAddressWithZeroModifier(uint64_t address, bool key_b)
{
    register uint64_t x16 asm("x16") = address;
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
bool AtomicAccessFitsBlock(uint64_t address, size_t bytes)
{
    return address % single_copy_atomic_block + bytes <= single_copy_atomic_block;
}

} // namespace

bool InterpreterVisitor::AtomicMemoryOperation(size_t size, Dynarmic::IR::AtomicOp op, Reg Rs,
                                               Reg Rn, Reg Rt)
{
    const uint64_t address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    const uint64_t operand = this->GetReg(Rs);
    if (!AtomicAccessFitsBlock(address, size_t{1} << size))
    {
        return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    uint64_t data = 0;
    switch (size)
    {
    case 0:
        data = AtomicMemoryOperationOfSize<uint8_t>(m_memory, address, operand, op);
        break;
    case 1:
        data = AtomicMemoryOperationOfSize<uint16_t>(m_memory, address, operand, op);
        break;
    case 2:
        data = AtomicMemoryOperationOfSize<uint32_t>(m_memory, address, operand, op);
        break;
    default:
        data = AtomicMemoryOperationOfSize<uint64_t>(m_memory, address, operand, op);
        break;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    this->SetReg(Rt, data);
    return true;
}

bool InterpreterVisitor::CompareAndSwap(size_t size, Reg Rs, Reg Rn, Reg Rt)
{
    const uint64_t address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    const uint64_t expected = this->GetReg(Rs);
    const uint64_t desired = this->GetReg(Rt);
    if (!AtomicAccessFitsBlock(address, size_t{1} << size))
    {
        return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    uint64_t data = 0;
    switch (size)
    {
    case 0:
        data = CompareAndSwapOfSize<uint8_t>(m_memory, address, expected, desired);
        break;
    case 1:
        data = CompareAndSwapOfSize<uint16_t>(m_memory, address, expected, desired);
        break;
    case 2:
        data = CompareAndSwapOfSize<uint32_t>(m_memory, address, expected, desired);
        break;
    default:
        data = CompareAndSwapOfSize<uint64_t>(m_memory, address, expected, desired);
        break;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    this->SetReg(Rs, data);
    return true;
}

bool InterpreterVisitor::LoadAcquireRCpc(size_t size, Reg Rn, Reg Rt)
{
    const uint64_t address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    uint64_t value = 0;
    switch (size)
    {
    case 0:
        value = ReadValue<uint8_t>(m_memory, address);
        break;
    case 1:
        value = ReadValue<uint16_t>(m_memory, address);
        break;
    case 2:
        value = ReadValue<uint32_t>(m_memory, address);
        break;
    default:
        value = ReadValue<uint64_t>(m_memory, address);
        break;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    this->SetReg(Rt, value);
    return true;
}

bool InterpreterVisitor::CASP(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt)
{
    if (static_cast<uint32_t>(Rs) % 2 != 0 || static_cast<uint32_t>(Rt) % 2 != 0)
    {
        return false;
    }
    const Reg Rs2 = Rs + 1;
    const Reg Rt2 = Rt + 1;
    const uint64_t address = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    if (!AtomicAccessFitsBlock(address, sz ? 16 : 8))
    {
        return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sz)
    {
        const std::array<uint64_t, 2> expected{this->GetReg(Rs), this->GetReg(Rs2)};
        const std::array<uint64_t, 2> desired{this->GetReg(Rt), this->GetReg(Rt2)};
        const std::array<uint64_t, 2> data = CompareAndSwap128(m_memory, address, expected, desired);
        this->SetReg(Rs, data[0]);
        this->SetReg(Rs2, data[1]);
    }
    else
    {
        const uint64_t expected = (this->GetReg(Rs2) << 32) | static_cast<uint32_t>(this->GetReg(Rs));
        const uint64_t desired = (this->GetReg(Rt2) << 32) | static_cast<uint32_t>(this->GetReg(Rt));
        const uint64_t data = CompareAndSwapOfSize<uint64_t>(m_memory, address, expected, desired);
        this->SetReg(Rs, static_cast<uint32_t>(data));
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
    const uint64_t offset = Dynarmic::concatenate(Imm<1>{S}, imm9).SignExtend<uint64_t>() << scale;
    const uint64_t base = Rn == Reg::SP ? this->GetSp() : this->GetReg(Rn);
    const uint64_t address = AuthenticateDataAddressWithZeroModifier(base, M) + offset;

    uint64_t data = 0;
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
    const int64_t offset = Dynarmic::concatenate(imm19, Imm<2>{0}).SignExtend<int64_t>();
    const uint64_t address = this->GetPc() + offset;

    uint64_t data = 0;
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
    const uint64_t size = 4 << opc.ZeroExtend();
    const uint64_t offset = imm19.SignExtend<uint64_t>() << 2;
    const uint64_t address = this->GetPc() + offset;

    VectorRegister data{};
    m_memory.ReadBlock(address, &data, size);
    this->SetVec(Vt, data);
    return true;
}

bool InterpreterVisitor::DC_ZVA(Reg Rt) {
    // Switch / Apple Silicon DCZID_EL0 block size is 64 bytes (4 << 4). Query hardware
    // on AArch64 when available so block size always matches what the guest observed.
    size_t block_size = 64;
#if defined(__aarch64__)
    uint64_t dczid = 0;
    asm volatile("mrs %0, dczid_el0" : "=r"(dczid));
    if ((dczid & 0x10) == 0) {
        block_size = size_t{4} << (dczid & 0xf);
    }
#endif
    const uint64_t addr = this->GetReg(Rt) & ~(static_cast<uint64_t>(block_size) - 1);
    std::array<uint8_t, 256> zeros{};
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

    uint64_t address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }

    const bool postindex = !not_postindex;
    const bool signed_ = opc.Bit<0>() != 0;
    const size_t scale = 2 + opc.Bit<1>();
    const size_t datasize = 8 << scale;
    const uint64_t offset = imm7.SignExtend<uint64_t>() << scale;

    if (!postindex) {
        address += offset;
    }

    const size_t dbytes = datasize / 8;
    switch (memop) {
    case MemOp::Store: {
        uint64_t data1 = this->GetReg(Rt);
        uint64_t data2 = this->GetReg(Rt2);
        m_memory.WriteBlock(address, &data1, dbytes);
        m_memory.WriteBlock(address + dbytes, &data2, dbytes);
        break;
    }
    case MemOp::Load: {
        uint64_t data1 = 0, data2 = 0;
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

    uint64_t address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }

    const bool postindex = !not_postindex;
    const size_t scale = 2 + opc.ZeroExtend<size_t>();
    const size_t datasize = 8 << scale;
    const uint64_t offset = imm7.SignExtend<uint64_t>() << scale;
    const size_t dbytes = datasize / 8;

    if (!postindex) {
        address += offset;
    }

    switch (memop) {
    case MemOp::Store: {
        VectorRegister data1 = VectorGetElement(this->GetVec(Vt), datasize);
        VectorRegister data2 = VectorGetElement(this->GetVec(Vt2), datasize);
        m_memory.WriteBlock(address, &data1, dbytes);
        m_memory.WriteBlock(address + dbytes, &data2, dbytes);
        break;
    }
    case MemOp::Load: {
        VectorRegister data1{}, data2{};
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

bool InterpreterVisitor::RegisterImmediate(bool wback, bool postindex, size_t scale, uint64_t offset,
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

    uint64_t address;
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
        uint64_t data = this->GetReg(Rt);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        uint64_t data = 0;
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
    const uint64_t offset = imm9.SignExtend<uint64_t>();

    return this->RegisterImmediate(wback, postindex, scale, offset, size, opc, Rn, Rt);
}

bool InterpreterVisitor::STRx_LDRx_imm_2(Imm<2> size, Imm<2> opc, Imm<12> imm12, Reg Rn, Reg Rt) {
    const bool wback = false;
    const bool postindex = false;
    const size_t scale = size.ZeroExtend<size_t>();
    const uint64_t offset = imm12.ZeroExtend<uint64_t>() << scale;

    return this->RegisterImmediate(wback, postindex, scale, offset, size, opc, Rn, Rt);
}

bool InterpreterVisitor::STURx_LDURx(Imm<2> size, Imm<2> opc, Imm<9> imm9, Reg Rn, Reg Rt) {
    const bool wback = false;
    const bool postindex = false;
    const size_t scale = size.ZeroExtend<size_t>();
    const uint64_t offset = imm9.SignExtend<uint64_t>();

    return this->RegisterImmediate(wback, postindex, scale, offset, size, opc, Rn, Rt);
}

bool InterpreterVisitor::SIMDImmediate(bool wback, bool postindex, size_t scale, uint64_t offset,
                                       MemOp memop, Reg Rn, Vec Vt) {
    const size_t datasize = 8 << scale;

    uint64_t address;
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
        VectorRegister data = VectorGetElement(this->GetVec(Vt), datasize);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        VectorRegister data{};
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
    const uint64_t offset = imm9.SignExtend<uint64_t>();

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
    const uint64_t offset = imm12.ZeroExtend<uint64_t>() << scale;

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
    const uint64_t offset = imm9.SignExtend<uint64_t>();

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
    const uint64_t offset = imm12.ZeroExtend<uint64_t>() << scale;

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
    const uint64_t offset = imm9.SignExtend<uint64_t>();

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
    const uint64_t offset = imm9.SignExtend<uint64_t>();

    return this->SIMDImmediate(wback, postindex, scale, offset, MemOp::Load, Rn, Vt);
}

bool InterpreterVisitor::RegisterOffset(size_t scale, uint8_t shift, Imm<2> size, Imm<1> opc_1,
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
    const uint64_t offset = this->ExtendReg(64, Rm, option, shift);

    uint64_t address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }
    address += offset;

    switch (memop) {
    case MemOp::Store: {
        uint64_t data = this->GetReg(Rt);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        uint64_t data = 0;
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
    const uint8_t shift = S ? static_cast<uint8_t>(scale) : 0;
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
    const uint8_t shift = S ? static_cast<uint8_t>(scale) : 0;
    if (!option.Bit<1>()) {
        // Unallocated encoding
        return false;
    }
    return this->RegisterOffset(scale, shift, size, opc_1, opc_0, Rm, option, Rn, Rt);
}

bool InterpreterVisitor::SIMDOffset(size_t scale, uint8_t shift, Imm<1> opc_0, Reg Rm, Imm<3> option,
                                    Reg Rn, Vec Vt) {
    const auto memop = opc_0 == 1 ? MemOp::Load : MemOp::Store;
    const size_t datasize = 8 << scale;

    // Operation
    const uint64_t offset = this->ExtendReg(64, Rm, option, shift);

    uint64_t address;
    if (Rn == Reg::SP) {
        address = this->GetSp();
    } else {
        address = this->GetReg(Rn);
    }
    address += offset;

    switch (memop) {
    case MemOp::Store: {
        VectorRegister data = VectorGetElement(this->GetVec(Vt), datasize);
        m_memory.WriteBlock(address, &data, datasize / 8);
        break;
    }
    case MemOp::Load: {
        VectorRegister data{};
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
    const uint8_t shift = S ? static_cast<uint8_t>(scale) : 0;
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
    const uint8_t shift = S ? static_cast<uint8_t>(scale) : 0;
    if (!option.Bit<1>()) {
        // Unallocated encoding
        return false;
    }
    return this->SIMDOffset(scale, shift, opc_0, Rm, option, Rn, Vt);
}

#if defined(__APPLE__)
std::optional<uint64_t> MatchAndExecuteOneInstruction(IMemory& memory, __darwin_mcontext64* context) {
    // Construct the interpreter. x0-x28, fp and lr are contiguous in the Darwin thread state.
    static_assert(offsetof(__darwin_arm_thread_state64, __fp) ==
                  offsetof(__darwin_arm_thread_state64, __x) + 29 * sizeof(uint64_t));
    static_assert(offsetof(__darwin_arm_thread_state64, __lr) ==
                  offsetof(__darwin_arm_thread_state64, __x) + 30 * sizeof(uint64_t));
    std::span<uint64_t, 31> regs(reinterpret_cast<uint64_t*>(context->__ss.__x), 31);
    std::span<VectorRegister, 32> vregs(reinterpret_cast<VectorRegister*>(context->__ns.__v), 32);
    uint64_t& sp = *reinterpret_cast<uint64_t*>(&context->__ss.__sp);
    const uint64_t& pc = *reinterpret_cast<uint64_t*>(&context->__ss.__pc);
#else
std::optional<uint64_t> MatchAndExecuteOneInstruction(IMemory& memory, mcontext_t* context,
                                                 fpsimd_context* fpsimd_context) {
    // Construct the interpreter.
    std::span<uint64_t, 31> regs(reinterpret_cast<uint64_t*>(context->regs), 31);
    std::span<VectorRegister, 32> vregs(reinterpret_cast<VectorRegister*>(fpsimd_context->vregs), 32);
    uint64_t& sp = *reinterpret_cast<uint64_t*>(&context->sp);
    const uint64_t& pc = *reinterpret_cast<uint64_t*>(&context->pc);
#endif

    InterpreterVisitor visitor(memory, regs, vregs, sp, pc);

    // Read the instruction at the program counter.
    uint32_t instruction = memory.Read32(pc);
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
