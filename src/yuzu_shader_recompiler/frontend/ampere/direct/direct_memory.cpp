// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>

#include "yuzu_common/logging/log.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/visitor.h"

// Memory instructions. Sizes (bits 73-75) are as Maxwell's: 0 U8, 1 S8, 2 U16, 3 S16, 4 32,
// 5 64, 6 128 bits. Byte offsets are bits 40-63, signed.
//
// Addresses: without bit 91 the register at 24 is the address, 64 bits wide when bit 72 is set.
// With bit 91 a uniform register is added (bits 32-37 for loads, 64-69 for stores and
// reductions); then bit 90 makes the register 64 bits wide and bit 72 the uniform one.

namespace Shader::Ampere {
namespace {

struct Size {
    int bits;
    bool is_signed;
};

Size MemorySize(uint32_t value) {
    switch (value) {
    case 0:
        return {8, false};
    case 1:
        return {8, true};
    case 2:
        return {16, false};
    case 3:
        return {16, true};
    case 4:
        return {32, false};
    case 5:
        return {64, false};
    case 6:
        return {128, false};
    default:
        return {0, false};
    }
}

} // Anonymous namespace

namespace {

/// A 64-bit address as (low, high) words, summed in 32-bit arithmetic so that pointer tracking
/// follows the low word back to the constant buffer that supplied it
struct Address64 {
    IR::U32 low;
    IR::U32 high;
};

Address64 AddAddresses(IR::IREmitter& ir, const Address64& a, const Address64& b) {
    const IR::U32 low = ir.IAdd(a.low, b.low);
    const IR::U32 carry{ir.Select(ir.ILessThan(low, a.low, false), ir.Imm32(1), ir.Imm32(0))};
    return {low, ir.IAdd(ir.IAdd(a.high, b.high), carry)};
}

} // Anonymous namespace

/// The address of a global access: the register at 24, the uniform register at uniform_bit (when
/// bit 91 is set) and the byte offset at 40-63
static IR::U64 GlobalAddress(Visitor& v, uint32_t uniform_bit) {
    const bool has_uniform = v.Bit(91);
    const IR::Reg reg = v.VReg(24);
    const bool reg_wide = has_uniform ? v.Bit(90) : v.Bit(72);
    std::optional<Address64> address;
    if (reg != IR::Reg::RZ) {
        address = Address64{v.X(reg), reg_wide ? v.X(v.Next(reg)) : v.ir.Imm32(0)};
    }
    if (has_uniform) {
        const IR::Reg ureg = v.UReg(uniform_bit);
        if (ureg != IR::Reg::RZ) {
            const Address64 uniform{v.X(ureg), v.Bit(72) ? v.X(v.Next(ureg)) : v.ir.Imm32(0)};
            // The uniform pointer first: it is the base the constant buffer supplied
            address = address ? AddAddresses(v.ir, uniform, *address) : uniform;
        }
    }
    const int64_t offset = SignedBits64(v.insn, 40, 24);
    if (!address) {
        return v.ir.Imm64(static_cast<uint64_t>(offset) & 0xffffffu);
    }
    const IR::U64 base{v.ir.PackUint2x32(v.ir.CompositeConstruct(address->low, address->high))};
    if (offset == 0) {
        return base;
    }
    return v.ir.IAdd(base, v.ir.Imm64(static_cast<uint64_t>(offset)));
}

void Visitor::LDG() {
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0, "LDG size");
    // Bits 64-67: a load predicate, reverse encoded (7 - P), bit 67 negating it. False loads zero.
    const PredOperand load_pred{7 - Bits(64, 3), Bit(67), false};
    const IR::U64 address = GlobalAddress(*this, 32);
    const IR::Reg dst = Dst();
    const auto load = [&]() -> IR::Value {
        switch (size.bits) {
        case 8:
            return size.is_signed ? ir.LoadGlobalS8(address) : ir.LoadGlobalU8(address);
        case 16:
            return size.is_signed ? ir.LoadGlobalS16(address) : ir.LoadGlobalU16(address);
        case 32:
            return ir.LoadGlobal32(address);
        case 64:
            return ir.LoadGlobal64(address);
        default:
            return ir.LoadGlobal128(address);
        }
    };
    Require(load_pred.IsAlways(), "LDG with a load predicate");
    const IR::Value value = load();
    if (size.bits <= 32) {
        X(dst, IR::U32{value});
        return;
    }
    for (int i = 0; i < size.bits / 32; ++i) {
        X(Next(dst, i), IR::U32{ir.CompositeExtract(value, static_cast<size_t>(i))});
    }
}

void Visitor::STG() {
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0, "STG size");
    const IR::U64 address = GlobalAddress(*this, 64);
    const IR::Reg data = VReg(32);
    switch (size.bits) {
    case 8:
        return size.is_signed ? ir.WriteGlobalS8(address, X(data)) : ir.WriteGlobalU8(address, X(data));
    case 16:
        return size.is_signed ? ir.WriteGlobalS16(address, X(data)) : ir.WriteGlobalU16(address, X(data));
    case 32:
        return ir.WriteGlobal32(address, X(data));
    case 64:
        return ir.WriteGlobal64(address, ir.CompositeConstruct(X(data), X(Next(data))));
    default:
        return ir.WriteGlobal128(address, ir.CompositeConstruct(X(data), X(Next(data)), X(Next(data, 2)),
                                                                X(Next(data, 3))));
    }
}

namespace {

enum class AtomicOp { Add, Min, Max, Inc, Dec, And, Or, Xor, Exch };

IR::U32 GlobalAtomic(IR::IREmitter& ir, const IR::U64& address, const IR::U32& value, uint32_t op,
                     bool is_signed) {
    switch (static_cast<AtomicOp>(op)) {
    case AtomicOp::Add:
        return IR::U32{ir.GlobalAtomicIAdd(address, value)};
    case AtomicOp::Min:
        return IR::U32{ir.GlobalAtomicIMin(address, value, is_signed)};
    case AtomicOp::Max:
        return IR::U32{ir.GlobalAtomicIMax(address, value, is_signed)};
    case AtomicOp::Inc:
        return ir.GlobalAtomicInc(address, value);
    case AtomicOp::Dec:
        return ir.GlobalAtomicDec(address, value);
    case AtomicOp::And:
        return IR::U32{ir.GlobalAtomicAnd(address, value)};
    case AtomicOp::Or:
        return IR::U32{ir.GlobalAtomicOr(address, value)};
    case AtomicOp::Xor:
        return IR::U32{ir.GlobalAtomicXor(address, value)};
    case AtomicOp::Exch:
        return IR::U32{ir.GlobalAtomicExchange(address, value)};
    }
    throw NotImplementedException("Atomic operation {}", op);
}

} // Anonymous namespace

void Visitor::ATOMG() {
    // Type at 73-75: 0 U32, 1 S32, 2 U64, 3 F32, 4 F16x2, 5 S64, 6 F64. The register address of
    // the uniform form (0x9a8) is 64 bits wide when bit 70 is set, not 90.
    const uint32_t type = Bits(73, 3);
    Require(type <= 1, "ATOMG type");
    Require(Bits(81, 3) == 7, "ATOMG predicate result");
    IR::U64 address;
    if (Opcode() == 0x9a8) {
        Require(VReg(24) == IR::Reg::RZ || Bit(70), "ATOMG 32-bit register address");
        const IR::Reg reg = VReg(24);
        std::optional<Address64> sum;
        if (reg != IR::Reg::RZ) {
            sum = Address64{X(reg), X(Next(reg))};
        }
        const IR::Reg ureg = UReg(64);
        if (ureg != IR::Reg::RZ) {
            const Address64 uniform{X(ureg), Bit(72) ? X(Next(ureg)) : ir.Imm32(0)};
            sum = sum ? AddAddresses(ir, uniform, *sum) : uniform;
        }
        Require(sum.has_value(), "ATOMG absolute address");
        address = IR::U64{ir.PackUint2x32(ir.CompositeConstruct(sum->low, sum->high))};
        const int64_t offset = SignedBits64(insn, 40, 24);
        if (offset != 0) {
            address = ir.IAdd(address, ir.Imm64(static_cast<uint64_t>(offset)));
        }
    } else {
        address = GlobalAddress(*this, 64);
    }
    const IR::U32 data = X(VReg(32));
    if (Opcode() == 0x3a9) {
        // CAS: compare at 32, new value at 64
        const IR::U32 swap = X(VReg(64));
        X(Dst(), IR::U32{ir.GlobalAtomicCompareExchange(address, swap, data)});
        return;
    }
    X(Dst(), GlobalAtomic(ir, address, data, Bits(87, 4), type == 1));
}

void Visitor::RED() {
    // A reduction without a result: op at 87-89, type at 73-75
    const uint32_t type = Bits(73, 3);
    Require(type <= 1 || type == 3, "RED type");
    const IR::U64 address = GlobalAddress(*this, 64);
    if (type == 3) {
        // F32: only addition exists
        Require(Bits(87, 3) == 0, "RED.F32 operation");
        (void)ir.GlobalAtomicF32Add(address, F(VReg(32)));
        return;
    }
    (void)GlobalAtomic(ir, address, X(VReg(32)), Bits(87, 3), type == 1);
}

namespace {

/// The byte offset of a local or shared access: the register at 24 (times the stride at 78-79
/// for shared memory), the uniform register when bit 91 is set and the offset at 40-63
IR::U32 WindowOffset(Visitor& v, uint32_t uniform_bit, bool scaled) {
    const IR::Reg reg = v.VReg(24);
    const bool has_uniform = v.Bit(91);
    const IR::Reg ureg = has_uniform ? v.UReg(uniform_bit) : IR::Reg::RZ;
    const uint32_t stride_shift = scaled ? v.Bits(78, 2) : 0;
    const int64_t offset = SignedBits64(v.insn, 40, 24);
    if (reg == IR::Reg::RZ && ureg == IR::Reg::RZ) {
        // An absolute offset
        return v.ir.Imm32(v.Bits(40, 24));
    }
    std::optional<IR::U32> sum;
    if (reg != IR::Reg::RZ) {
        IR::U32 value = v.X(reg);
        if (stride_shift != 0) {
            // X4, X8 and X16 strides
            value = v.ir.ShiftLeftLogical(value, v.ir.Imm32(stride_shift + 1));
        }
        sum = value;
    }
    if (ureg != IR::Reg::RZ) {
        sum = sum ? IR::U32{v.ir.IAdd(*sum, v.X(ureg))} : v.X(ureg);
    }
    if (offset != 0) {
        sum = v.ir.IAdd(*sum, v.ir.Imm32(static_cast<uint32_t>(offset)));
    }
    return *sum;
}

/// Local memory is one array of words. When the program uses both ends of its window, the high
/// end is rotated in front of the low one (as the Maxwell translator does for native programs).
std::pair<IR::U32, IR::U32> LocalWordOffset(Visitor& v, IR::U32 offset) {
    if (const uint32_t high_size = v.env.LocalMemoryHighSize(); high_size != 0) {
        constexpr uint32_t address_mask = 0xFFFFFF;
        if (offset.IsImmediate()) {
            offset = v.ir.Imm32((offset.U32() + high_size) & address_mask);
        } else {
            offset = v.ir.BitwiseAnd(v.ir.IAdd(offset, v.ir.Imm32(high_size)), v.ir.Imm32(address_mask));
        }
    }
    if (offset.IsImmediate()) {
        return {v.ir.Imm32(offset.U32() / 4), offset};
    }
    return {v.ir.ShiftRightArithmetic(offset, v.ir.Imm32(2)), offset};
}

IR::U32 LoadLocalWord(Visitor& v, const IR::U32& word_offset, const IR::U32& offset) {
    const IR::U1 in_bounds = v.ir.ILessThan(offset, v.ir.Imm32(v.env.LocalMemorySize()), false);
    return IR::U32{v.ir.Select(in_bounds, v.ir.LoadLocal(word_offset), v.ir.Imm32(0))};
}

} // Anonymous namespace

void Visitor::LDL() {
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0, "LDL size");
    const auto [word_offset, offset] = LocalWordOffset(*this, WindowOffset(*this, 32, false));
    const IR::Reg dst = Dst();
    const IR::U32 word = LoadLocalWord(*this, word_offset, offset);
    if (size.bits < 32) {
        const IR::U32 bit = ir.BitwiseAnd(ir.ShiftLeftLogical(offset, ir.Imm32(3)),
                                          ir.Imm32(size.bits == 8 ? 24 : 16));
        X(dst, ir.BitFieldExtract(word, bit, ir.Imm32(size.bits), size.is_signed));
        return;
    }
    X(dst, word);
    for (int i = 1; i < size.bits / 32; ++i) {
        X(Next(dst, i), LoadLocalWord(*this, ir.IAdd(word_offset, ir.Imm32(i)),
                                      ir.IAdd(offset, ir.Imm32(i * 4))));
    }
}

void Visitor::STL() {
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0, "STL size");
    const auto [word_offset, offset] = LocalWordOffset(*this, WindowOffset(*this, 64, false));
    if (offset.IsImmediate() && offset.U32() >= env.LocalMemorySize()) {
        LOG_WARNING(Shader, "Storing local memory at 0x{:x} with a size of 0x{:x}, dropping", offset.U32(),
                    env.LocalMemorySize());
        return;
    }
    const IR::Reg data = VReg(32);
    if (size.bits < 32) {
        const IR::U32 bit = ir.BitwiseAnd(ir.ShiftLeftLogical(offset, ir.Imm32(3)),
                                          ir.Imm32(size.bits == 8 ? 24 : 16));
        ir.WriteLocal(word_offset,
                      ir.BitFieldInsert(ir.LoadLocal(word_offset), X(data), bit, ir.Imm32(size.bits)));
        return;
    }
    ir.WriteLocal(word_offset, X(data));
    for (int i = 1; i < size.bits / 32; ++i) {
        ir.WriteLocal(ir.IAdd(word_offset, ir.Imm32(i)), X(Next(data, i)));
    }
}

void Visitor::LDS() {
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0, "LDS size");
    const IR::U32 offset = WindowOffset(*this, 32, true);
    const IR::Value value = ir.LoadShared(size.bits, size.is_signed, offset);
    const IR::Reg dst = Dst();
    if (size.bits <= 32) {
        X(dst, IR::U32{value});
        return;
    }
    for (int i = 0; i < size.bits / 32; ++i) {
        X(Next(dst, i), IR::U32{ir.CompositeExtract(value, static_cast<size_t>(i))});
    }
}

void Visitor::LDSM() {
    // LDSM.16.M88.{1,2,4} / LDSM.16.MT88.{1,2,4} Rd, [Ra + imm]: loads 8x8 matrices of 16-bit values
    // from shared memory for the whole warp (PTX ldmatrix). Bits 72-73 give the number of matrices
    // (1, 2 or 4) and bit 78 transposes them. Lanes 8 j .. 8 j + 7 give the addresses of the eight
    // 16-byte rows of matrix j, which goes to Rd + j: lane 4 r + q gets word q of row r, or with
    // the transpose, the values of column r in rows 2 q (low half) and 2 q + 1 (high half).
    Require(Bits(72, 2) < 3 && (insn.words[2] & ~0x4300u) == 0, "LDSM mode");
    const uint32_t count = 1u << Bits(72, 2);
    const bool transpose = Bit(78);
    const IR::U32 address = WindowOffset(*this, 64, false);
    const IR::U32 lane = ir.LaneId();
    const IR::U32 r = ir.ShiftRightLogical(lane, ir.Imm32(2));
    const IR::U32 q = ir.BitwiseAnd(lane, ir.Imm32(3u));
    const auto row_address = [&](const IR::U32& source_lane) {
        return ir.ShuffleIndex(address, source_lane, ir.Imm32(31), ir.Imm32(0));
    };
    std::array<IR::U32, 4> values;
    for (uint32_t j = 0; j < count; ++j) {
        if (!transpose) {
            const IR::U32 row = row_address(ir.IAdd(r, ir.Imm32(8 * j)));
            values[j] = IR::U32{ir.LoadShared(32, false, ir.IAdd(row, ir.ShiftLeftLogical(q, ir.Imm32(2))))};
            continue;
        }
        const IR::U32 first_row = ir.IAdd(ir.ShiftLeftLogical(q, ir.Imm32(1)), ir.Imm32(8 * j));
        const IR::U32 column = ir.ShiftLeftLogical(r, ir.Imm32(1));
        const IR::U32 low{ir.LoadShared(16, false, ir.IAdd(row_address(first_row), column))};
        const IR::U32 high{ir.LoadShared(16, false, ir.IAdd(row_address(ir.IAdd(first_row, ir.Imm32(1))), column))};
        values[j] = ir.BitwiseOr(low, ir.ShiftLeftLogical(high, ir.Imm32(16)));
    }
    const IR::Reg dst = Dst();
    for (uint32_t j = 0; j < count; ++j) {
        X(Next(dst, static_cast<int>(j)), values[j]);
    }
}

void Visitor::STS() {
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0, "STS size");
    const IR::U32 offset = WindowOffset(*this, 64, true);
    const IR::Reg data = VReg(32);
    switch (size.bits) {
    case 8:
    case 16:
    case 32:
        return ir.WriteShared(size.bits, offset, X(data));
    case 64:
        return ir.WriteShared(64, offset, ir.CompositeConstruct(X(data), X(Next(data))));
    default:
        return ir.WriteShared(128, offset, ir.CompositeConstruct(X(data), X(Next(data)), X(Next(data, 2)),
                                                                 X(Next(data, 3))));
    }
}

void Visitor::MEMBAR() {
    // Scope at 76-78: 0 CTA, 1 SM, 2 GPU, 3 system
    if (Bits(76, 3) == 0) {
        ir.WorkgroupMemoryBarrier();
    } else {
        ir.DeviceMemoryBarrier();
    }
}

void Visitor::BAR() {
    ir.Barrier();
}

void Visitor::LDC() {
    // Rd = c[bank][Ra + offset]; offset at 38-53 (signed), bank at 54-58, size at 73-75, mode
    // at 78-79 (0 indexed, 2 .IS: the address holds the bank in its high half)
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0 && size.bits <= 64, "LDC size");
    const uint32_t mode = Bits(78, 2);
    Require(mode == 0 || mode == 2, "LDC mode");
    Require(!Bit(91), "LDC bindless");
    const IR::U32 reg = X(VReg(24));
    const int32_t imm = static_cast<int32_t>(SignedBits64(insn, 38, 16));
    IR::U32 bank = ir.Imm32(Bits(54, 5));
    IR::U32 offset;
    if (VReg(24) == IR::Reg::RZ) {
        offset = ir.Imm32(Bits(38, 16));
    } else {
        offset = ir.IAdd(reg, ir.Imm32(imm));
    }
    if (mode == 2) {
        bank = ir.IAdd(bank, ir.BitFieldExtract(offset, ir.Imm32(16), ir.Imm32(16)));
        offset = ir.BitFieldExtract(offset, ir.Imm32(0), ir.Imm32(16));
    }
    const IR::Reg dst = Dst();
    if (size.bits == 64) {
        const IR::Value vector = ir.GetCbuf(bank, offset, 64, false);
        X(dst, IR::U32{ir.CompositeExtract(vector, 0)});
        X(Next(dst), IR::U32{ir.CompositeExtract(vector, 1)});
        return;
    }
    X(dst, IR::U32{ir.GetCbuf(bank, offset, size.bits, size.is_signed)});
}

void Visitor::ULDC() {
    // URd = c[bank][offset] (0xab9) or c[bank][URa + offset] (0xabb, URa at 24); offset at 38-53,
    // bank at 54-58, size at 73-75
    const Size size = MemorySize(Bits(73, 3));
    Require(size.bits != 0 && size.bits <= 64, "ULDC size");
    const IR::U32 bank = ir.Imm32(Bits(54, 5));
    const uint32_t imm = Bits(38, 16);
    const IR::Reg dst = Dst();
    if (Opcode() == 0xab9) {
        if (size.bits == 64) {
            // Two words, each its own constant buffer read for pointer tracking
            X(dst, ir.GetCbuf(bank, ir.Imm32(imm)));
            X(Next(dst), ir.GetCbuf(bank, ir.Imm32(imm + 4)));
            return;
        }
        X(dst, IR::U32{ir.GetCbuf(bank, ir.Imm32(imm), size.bits, size.is_signed)});
        return;
    }
    const IR::U32 offset =
        ir.IAdd(X(UReg(24)), ir.Imm32(static_cast<uint32_t>(SignedBits64(insn, 38, 16))));
    if (size.bits == 64) {
        const IR::Value vector = ir.GetCbuf(bank, offset, 64, false);
        X(dst, IR::U32{ir.CompositeExtract(vector, 0)});
        X(Next(dst), IR::U32{ir.CompositeExtract(vector, 1)});
        return;
    }
    X(dst, IR::U32{ir.GetCbuf(bank, offset, size.bits, size.is_signed)});
}

} // namespace Shader::Ampere
