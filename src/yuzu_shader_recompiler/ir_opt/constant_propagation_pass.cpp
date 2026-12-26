// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <tuple>
#include <type_traits>

#include "common/bit_cast.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ir/ir_emitter.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {
namespace {
// Metaprogramming stuff to get arguments information out of a lambda
template <typename Func>
struct LambdaTraits : LambdaTraits<decltype(&std::remove_reference_t<Func>::operator())> {};

template <typename ReturnType, typename LambdaType, typename... Args>
struct LambdaTraits<ReturnType (LambdaType::*)(Args...) const> {
    template <size_t I>
    using ArgType = std::tuple_element_t<I, std::tuple<Args...>>;

    static constexpr size_t NUM_ARGS{sizeof...(Args)};
};

template <typename T>
[[nodiscard]] T Arg(const IR::Value& value) {
    if constexpr (std::is_same_v<T, bool>) {
        return value.U1();
    } else if constexpr (std::is_same_v<T, uint32_t>) {
        return value.U32();
    } else if constexpr (std::is_same_v<T, int32_t>) {
        return static_cast<int32_t>(value.U32());
    } else if constexpr (std::is_same_v<T, float>) {
        return value.F32();
    } else if constexpr (std::is_same_v<T, uint64_t>) {
        return value.U64();
    }
}

template <typename T, typename ImmFn>
bool FoldCommutative(IR::Inst& inst, ImmFn&& imm_fn) {
    const IR::Value lhs{inst.Arg(0)};
    const IR::Value rhs{inst.Arg(1)};

    const bool is_lhs_immediate{lhs.IsImmediate()};
    const bool is_rhs_immediate{rhs.IsImmediate()};

    if (is_lhs_immediate && is_rhs_immediate) {
        const auto result{imm_fn(Arg<T>(lhs), Arg<T>(rhs))};
        inst.ReplaceUsesWith(IR::Value{result});
        return false;
    }
    if (is_lhs_immediate && !is_rhs_immediate) {
        IR::Inst* const rhs_inst{rhs.InstRecursive()};
        if (rhs_inst->GetOpcode() == inst.GetOpcode() && rhs_inst->Arg(1).IsImmediate()) {
            const auto combined{imm_fn(Arg<T>(lhs), Arg<T>(rhs_inst->Arg(1)))};
            inst.SetArg(0, rhs_inst->Arg(0));
            inst.SetArg(1, IR::Value{combined});
        } else {
            // Normalize
            inst.SetArg(0, rhs);
            inst.SetArg(1, lhs);
        }
    }
    if (!is_lhs_immediate && is_rhs_immediate) {
        const IR::Inst* const lhs_inst{lhs.InstRecursive()};
        if (lhs_inst->GetOpcode() == inst.GetOpcode() && lhs_inst->Arg(1).IsImmediate()) {
            const auto combined{imm_fn(Arg<T>(rhs), Arg<T>(lhs_inst->Arg(1)))};
            inst.SetArg(0, lhs_inst->Arg(0));
            inst.SetArg(1, IR::Value{combined});
        }
    }
    return true;
}

template <typename Func>
bool FoldWhenAllImmediates(IR::Inst& inst, Func&& func) {
    if (!inst.AreAllArgsImmediates() || inst.HasAssociatedPseudoOperation()) {
        return false;
    }
    using Indices = std::make_index_sequence<LambdaTraits<decltype(func)>::NUM_ARGS>;
    inst.ReplaceUsesWith(EvalImmediates(inst, func, Indices{}));
    return true;
}

bool CanFoldWithZeroSign(IR::Inst& inst) {
    return !inst.GetAssociatedPseudoOperation(IR::Opcode::GetCarryFromOp) &&
           !inst.GetAssociatedPseudoOperation(IR::Opcode::GetOverflowFromOp);
}

void ReplaceU32WithZeroSign(IR::Inst& inst, uint32_t result) {
    // These flags describe the 32-bit result, as in the GPU backend.
    // Resolve them before replacing the parent instruction that owns them.
    if (IR::Inst* zero = inst.GetAssociatedPseudoOperation(IR::Opcode::GetZeroFromOp)) {
        zero->ReplaceUsesWith(IR::Value{result == 0});
    }
    if (IR::Inst* sign = inst.GetAssociatedPseudoOperation(IR::Opcode::GetSignFromOp)) {
        sign->ReplaceUsesWith(IR::Value{(result & 0x80000000U) != 0});
    }
    inst.ReplaceUsesWith(IR::Value{result});
}

template <typename Func>
bool FoldWhenAllImmediatesWithZeroSign(IR::Inst& inst, Func&& func) {
    if (!inst.AreAllArgsImmediates() || !CanFoldWithZeroSign(inst)) {
        return false;
    }
    using Indices = std::make_index_sequence<LambdaTraits<decltype(func)>::NUM_ARGS>;
    ReplaceU32WithZeroSign(inst, EvalImmediates(inst, func, Indices{}).U32());
    return true;
}

bool IsUndefValue(const IR::Value& value) noexcept {
    if (value.IsImmediate() || value.IsEmpty()) {
        return false;
    }
    switch (value.Inst()->GetOpcode()) {
    case IR::Opcode::UndefU1:
    case IR::Opcode::UndefU8:
    case IR::Opcode::UndefU16:
    case IR::Opcode::UndefU32:
    case IR::Opcode::UndefU64:
        return true;
    default:
        return false;
    }
}

void FoldBitwise32(IR::Inst& inst) {
    if (!CanFoldWithZeroSign(inst)) {
        return;
    }
    const IR::Value lhs = inst.Arg(0).Resolve();
    const IR::Value rhs = inst.Arg(1).Resolve();
    const bool both_immediate = lhs.IsImmediate() && rhs.IsImmediate();
    uint32_t result{};
    switch (inst.GetOpcode()) {
    case IR::Opcode::BitwiseAnd32:
        if (lhs == IR::Value{0U} || rhs == IR::Value{0U}) {
            result = 0;
        } else if (both_immediate) {
            result = lhs.U32() & rhs.U32();
        } else if (!inst.HasAssociatedPseudoOperation()) {
            if (lhs == IR::Value{0xffffffffU}) {
                inst.ReplaceUsesWith(rhs);
                return;
            }
            if (rhs == IR::Value{0xffffffffU}) {
                inst.ReplaceUsesWith(lhs);
                return;
            }
            if (lhs == rhs && !IsUndefValue(lhs)) {
                inst.ReplaceUsesWith(lhs);
                return;
            }
            FoldCommutative<uint32_t>(inst, [](uint32_t a, uint32_t b) { return a & b; });
            return;
        } else {
            return;
        }
        break;
    case IR::Opcode::BitwiseOr32:
        if (lhs == IR::Value{0xffffffffU} || rhs == IR::Value{0xffffffffU}) {
            result = 0xffffffffU;
        } else if (both_immediate) {
            result = lhs.U32() | rhs.U32();
        } else if (!inst.HasAssociatedPseudoOperation()) {
            if (lhs == IR::Value{0U}) {
                inst.ReplaceUsesWith(rhs);
                return;
            }
            if (rhs == IR::Value{0U}) {
                inst.ReplaceUsesWith(lhs);
                return;
            }
            if (lhs == rhs && !IsUndefValue(lhs)) {
                inst.ReplaceUsesWith(lhs);
                return;
            }
            FoldCommutative<uint32_t>(inst, [](uint32_t a, uint32_t b) { return a | b; });
            return;
        } else {
            return;
        }
        break;
    case IR::Opcode::BitwiseXor32:
        if (both_immediate) {
            result = lhs.U32() ^ rhs.U32();
        } else if (lhs == rhs && !IsUndefValue(lhs)) {
            // Only the same resolved SSA definition qualifies, not equivalent-looking reads.
            result = 0;
        } else if (!inst.HasAssociatedPseudoOperation()) {
            if (lhs == IR::Value{0U}) {
                inst.ReplaceUsesWith(rhs);
                return;
            }
            if (rhs == IR::Value{0U}) {
                inst.ReplaceUsesWith(lhs);
                return;
            }
            FoldCommutative<uint32_t>(inst, [](uint32_t a, uint32_t b) { return a ^ b; });
            return;
        } else {
            return;
        }
        break;
    default:
        return;
    }
    ReplaceU32WithZeroSign(inst, result);
}

void FoldBitwiseNot32(IR::Inst& inst) {
    if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    const IR::Value value = inst.Arg(0).Resolve();
    if (value.IsImmediate()) {
        inst.ReplaceUsesWith(IR::Value{~value.U32()});
        return;
    }
    if (IR::Inst* const inner = value.TryInstRecursive();
        inner && inner->GetOpcode() == IR::Opcode::BitwiseNot32) {
        inst.ReplaceUsesWith(inner->Arg(0));
    }
}

void FoldBitFieldExtract(IR::Inst& inst, bool is_signed) {
    if (FoldWhenAllImmediatesWithZeroSign(inst, [&](uint32_t base, uint32_t shift, uint32_t count) -> uint32_t {
            // A throw here fails the whole shader, so fields past bit 31 fold the way the hardware
            // reads them instead.
            if (count == 0) {
                return 0;
            }
            if (shift >= 32) {
                return is_signed ? static_cast<uint32_t>(static_cast<int32_t>(base) >> 31) : 0U;
            }
            const uint32_t width = std::min(count, 32 - shift);
            const uint32_t result = (base >> shift) & (~uint32_t{0} >> (32 - width));
            if (!is_signed) {
                return result;
            }
            // Extend the field's sign using unsigned arithmetic, including width == 32.
            const uint32_t sign_bit = 1U << (width - 1);
            return (result ^ sign_bit) - sign_bit;
        })) {
        return;
    }
    if (!CanFoldWithZeroSign(inst)) {
        return;
    }
    const IR::Value base = inst.Arg(0).Resolve();
    const IR::Value shift = inst.Arg(1).Resolve();
    const IR::Value count = inst.Arg(2).Resolve();
    if (count.IsImmediate() && count.U32() == 0U) {
        ReplaceU32WithZeroSign(inst, 0U);
        return;
    }
    if (!is_signed && shift.IsImmediate() && shift.U32() >= 32U) {
        ReplaceU32WithZeroSign(inst, 0U);
        return;
    }
    if (!inst.HasAssociatedPseudoOperation() && shift.IsImmediate() && count.IsImmediate() &&
        shift.U32() == 0U && count.U32() >= 32U) {
        inst.ReplaceUsesWith(base);
    }
}

void FoldBitFieldInsert(IR::Inst& inst) {
    if (FoldWhenAllImmediates(inst, [](uint32_t base, uint32_t insert, uint32_t offset, uint32_t bits) {
            if (bits == 0 || offset >= 32) {
                return base;
            }
            const uint32_t width = std::min(bits, 32 - offset);
            const uint32_t field = width == 32 ? ~0U : (1U << width) - 1;
            return (base & ~(field << offset)) | ((insert & field) << offset);
        })) {
        return;
    }
    if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    const IR::Value offset = inst.Arg(2).Resolve();
    const IR::Value bits = inst.Arg(3).Resolve();
    if ((bits.IsImmediate() && bits.U32() == 0U) || (offset.IsImmediate() && offset.U32() >= 32U)) {
        inst.ReplaceUsesWith(inst.Arg(0));
        return;
    }
    if (offset.IsImmediate() && bits.IsImmediate() && offset.U32() == 0U && bits.U32() >= 32U) {
        inst.ReplaceUsesWith(inst.Arg(1));
    }
}

void FoldIMul32(IR::Inst& inst) {
    if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    if (!FoldCommutative<uint32_t>(inst, [](uint32_t a, uint32_t b) { return a * b; })) {
        return;
    }
    const IR::Value rhs = inst.Arg(1).Resolve();
    if (!rhs.IsImmediate()) {
        return;
    }
    const uint32_t c = rhs.U32();
    if (c == 0U) {
        inst.ReplaceUsesWith(IR::Value{0U});
    } else if (c == 1U) {
        inst.ReplaceUsesWith(inst.Arg(0));
    }
}

void FoldINeg32(IR::Inst& inst) {
    if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    const IR::Value value = inst.Arg(0).Resolve();
    if (value.IsImmediate()) {
        inst.ReplaceUsesWith(IR::Value{0U - value.U32()});
        return;
    }
    if (IR::Inst* const inner = value.TryInstRecursive();
        inner && inner->GetOpcode() == IR::Opcode::INeg32) {
        inst.ReplaceUsesWith(inner->Arg(0));
    }
}

void FoldIAbs32(IR::Inst& inst) {
    if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    const IR::Value value = inst.Arg(0).Resolve();
    if (value.IsImmediate()) {
        const uint32_t a = value.U32();
        inst.ReplaceUsesWith(IR::Value{(a & 0x80000000U) ? (0U - a) : a});
        return;
    }
    if (IR::Inst* const inner = value.TryInstRecursive()) {
        if (inner->GetOpcode() == IR::Opcode::IAbs32) {
            inst.ReplaceUsesWith(value);
        } else if (inner->GetOpcode() == IR::Opcode::INeg32) {
            inst.SetArg(0, inner->Arg(0));
        }
    }
}

void FoldShift32(IR::Inst& inst) {
    if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    const IR::Opcode op = inst.GetOpcode();
    const IR::Value lhs = inst.Arg(0).Resolve();
    const IR::Value rhs = inst.Arg(1).Resolve();
    if (lhs.IsImmediate() && rhs.IsImmediate()) {
        const uint32_t a = lhs.U32();
        const uint32_t s = rhs.U32();
        uint32_t r{};
        if (op == IR::Opcode::ShiftLeftLogical32) {
            r = s >= 32U ? 0U : (a << s);
        } else if (op == IR::Opcode::ShiftRightLogical32) {
            r = s >= 32U ? 0U : (a >> s);
        } else {
            r = static_cast<uint32_t>(static_cast<int32_t>(a) >> std::min(s, 31U));
        }
        inst.ReplaceUsesWith(IR::Value{r});
        return;
    }
    if (rhs.IsImmediate() && rhs.U32() == 0U) {
        inst.ReplaceUsesWith(lhs);
        return;
    }
    if (lhs.IsImmediate() && lhs.U32() == 0U) {
        inst.ReplaceUsesWith(IR::Value{0U});
        return;
    }
    if (rhs.IsImmediate() && rhs.U32() < 32U && !lhs.IsImmediate()) {
        IR::Inst* const inner = lhs.TryInstRecursive();
        if (inner && inner->GetOpcode() == op && inner->Arg(1).IsImmediate() &&
            inner->Arg(1).U32() < 32U) {
            const uint32_t combined = inner->Arg(1).U32() + rhs.U32();
            if (op == IR::Opcode::ShiftRightArithmetic32) {
                inst.SetArg(0, inner->Arg(0));
                inst.SetArg(1, IR::Value{std::min(combined, 31U)});
            } else if (combined >= 32U) {
                inst.ReplaceUsesWith(IR::Value{0U});
            } else {
                inst.SetArg(0, inner->Arg(0));
                inst.SetArg(1, IR::Value{combined});
            }
        }
    }
}

/// Return true when all values in a range are equal
template <typename Range>
bool AreEqual(const Range& range) {
    auto resolver{[](const auto& value) { return value.Resolve(); }};
    auto equal{[](const IR::Value& lhs, const IR::Value& rhs) {
        if (lhs == rhs) {
            return true;
        }
        // Not equal, but try to match if they read the same constant buffer
        if (!lhs.IsImmediate() && !rhs.IsImmediate() &&
            lhs.Inst()->GetOpcode() == IR::Opcode::GetCbufU32 &&
            rhs.Inst()->GetOpcode() == IR::Opcode::GetCbufU32 &&
            lhs.Inst()->Arg(0) == rhs.Inst()->Arg(0) && lhs.Inst()->Arg(1) == rhs.Inst()->Arg(1)) {
            return true;
        }
        return false;
    }};
    return std::ranges::adjacent_find(range, std::not_fn(equal), resolver) == std::end(range);
}

void FoldGetRegister(IR::Inst& inst) {
    if (inst.Arg(0).Reg() == IR::Reg::RZ) {
        inst.ReplaceUsesWith(IR::Value{uint32_t{0}});
    }
}

void FoldGetPred(IR::Inst& inst) {
    if (inst.Arg(0).Pred() == IR::Pred::PT) {
        inst.ReplaceUsesWith(IR::Value{true});
    }
}

/// Replaces the XMAD pattern generated by an integer FMA
bool FoldXmadMultiplyAdd(IR::Block& block, IR::Inst& inst) {
    /*
     * We are looking for this specific pattern:
     *   %6      = BitFieldUExtract %op_b, #0, #16
     *   %7      = BitFieldUExtract %op_a', #16, #16
     *   %8      = IMul32 %6, %7
     *   %10     = BitFieldUExtract %op_a', #0, #16
     *   %11     = BitFieldInsert %8, %10, #16, #16
     *   %15     = BitFieldUExtract %op_b, #0, #16
     *   %16     = BitFieldUExtract %op_a, #0, #16
     *   %17     = IMul32 %15, %16
     *   %18     = IAdd32 %17, %op_c
     *   %22     = BitFieldUExtract %op_b, #16, #16
     *   %23     = BitFieldUExtract %11, #16, #16
     *   %24     = IMul32 %22, %23
     *   %25     = ShiftLeftLogical32 %24, #16
     *   %26     = ShiftLeftLogical32 %11, #16
     *   %27     = IAdd32 %26, %18
     *   %result = IAdd32 %25, %27
     *
     * And replace it with:
     *  %temp   = IMul32 %op_a, %op_b
     *  %result = IAdd32 %temp, %op_c
     *
     * This optimization has been proven safe by Nvidia's compiler logic being reversed.
     * (If Nvidia generates this code from 'fma(a, b, c)', we can do the same in the reverse order.)
     */
    const IR::Value zero{0u};
    const IR::Value sixteen{16u};
    IR::Inst* const _25{inst.Arg(0).TryInstRecursive()};
    IR::Inst* const _27{inst.Arg(1).TryInstRecursive()};
    if (!_25 || !_27) {
        return false;
    }
    if (_27->GetOpcode() != IR::Opcode::IAdd32) {
        return false;
    }
    if (_25->GetOpcode() != IR::Opcode::ShiftLeftLogical32 || _25->Arg(1) != sixteen) {
        return false;
    }
    IR::Inst* const _24{_25->Arg(0).TryInstRecursive()};
    if (!_24 || _24->GetOpcode() != IR::Opcode::IMul32) {
        return false;
    }
    IR::Inst* const _22{_24->Arg(0).TryInstRecursive()};
    IR::Inst* const _23{_24->Arg(1).TryInstRecursive()};
    if (!_22 || !_23) {
        return false;
    }
    if (_22->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (_23->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (_22->Arg(1) != sixteen || _22->Arg(2) != sixteen) {
        return false;
    }
    if (_23->Arg(1) != sixteen || _23->Arg(2) != sixteen) {
        return false;
    }
    IR::Inst* const _11{_23->Arg(0).TryInstRecursive()};
    if (!_11 || _11->GetOpcode() != IR::Opcode::BitFieldInsert) {
        return false;
    }
    if (_11->Arg(2) != sixteen || _11->Arg(3) != sixteen) {
        return false;
    }
    IR::Inst* const _8{_11->Arg(0).TryInstRecursive()};
    IR::Inst* const _10{_11->Arg(1).TryInstRecursive()};
    if (!_8 || !_10) {
        return false;
    }
    if (_8->GetOpcode() != IR::Opcode::IMul32) {
        return false;
    }
    if (_10->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    IR::Inst* const _6{_8->Arg(0).TryInstRecursive()};
    IR::Inst* const _7{_8->Arg(1).TryInstRecursive()};
    if (!_6 || !_7) {
        return false;
    }
    if (_6->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (_7->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (_6->Arg(1) != zero || _6->Arg(2) != sixteen) {
        return false;
    }
    if (_7->Arg(1) != sixteen || _7->Arg(2) != sixteen) {
        return false;
    }
    IR::Inst* const _26{_27->Arg(0).TryInstRecursive()};
    IR::Inst* const _18{_27->Arg(1).TryInstRecursive()};
    if (!_26 || !_18) {
        return false;
    }
    if (_26->GetOpcode() != IR::Opcode::ShiftLeftLogical32 || _26->Arg(1) != sixteen) {
        return false;
    }
    if (_26->Arg(0).InstRecursive() != _11) {
        return false;
    }
    if (_18->GetOpcode() != IR::Opcode::IAdd32) {
        return false;
    }
    IR::Inst* const _17{_18->Arg(0).TryInstRecursive()};
    if (!_17 || _17->GetOpcode() != IR::Opcode::IMul32) {
        return false;
    }
    IR::Inst* const _15{_17->Arg(0).TryInstRecursive()};
    IR::Inst* const _16{_17->Arg(1).TryInstRecursive()};
    if (!_15 || !_16) {
        return false;
    }
    if (_15->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (_16->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (_15->Arg(1) != zero || _16->Arg(1) != zero || _10->Arg(1) != zero) {
        return false;
    }
    if (_15->Arg(2) != sixteen || _16->Arg(2) != sixteen || _10->Arg(2) != sixteen) {
        return false;
    }
    const std::array<IR::Value, 3> op_as{
        _7->Arg(0).Resolve(),
        _16->Arg(0).Resolve(),
        _10->Arg(0).Resolve(),
    };
    const std::array<IR::Value, 3> op_bs{
        _22->Arg(0).Resolve(),
        _6->Arg(0).Resolve(),
        _15->Arg(0).Resolve(),
    };
    const IR::U32 op_c{_18->Arg(1)};
    if (!AreEqual(op_as) || !AreEqual(op_bs)) {
        return false;
    }
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    inst.ReplaceUsesWith(ir.IAdd(ir.IMul(IR::U32{op_as[0]}, IR::U32{op_bs[1]}), op_c));
    return true;
}

/// Replaces the pattern generated by two XMAD multiplications
bool FoldXmadMultiply(IR::Block& block, IR::Inst& inst) {
    /*
     * We are looking for this pattern:
     *   %rhs_bfe = BitFieldUExtract %factor_a, #0, #16
     *   %rhs_mul = IMul32 %rhs_bfe, %factor_b
     *   %lhs_bfe = BitFieldUExtract %factor_a, #16, #16
     *   %rhs_mul = IMul32 %lhs_bfe, %factor_b
     *   %lhs_shl = ShiftLeftLogical32 %rhs_mul, #16
     *   %result  = IAdd32 %lhs_shl, %rhs_mul
     *
     * And replacing it with
     *   %result  = IMul32 %factor_a, %factor_b
     *
     * This optimization has been proven safe by LLVM and MSVC.
     */
    IR::Inst* const lhs_shl{inst.Arg(0).TryInstRecursive()};
    IR::Inst* const rhs_mul{inst.Arg(1).TryInstRecursive()};
    if (!lhs_shl || !rhs_mul) {
        return false;
    }
    if (lhs_shl->GetOpcode() != IR::Opcode::ShiftLeftLogical32 ||
        lhs_shl->Arg(1) != IR::Value{16U}) {
        return false;
    }
    IR::Inst* const lhs_mul{lhs_shl->Arg(0).TryInstRecursive()};
    if (!lhs_mul) {
        return false;
    }
    if (lhs_mul->GetOpcode() != IR::Opcode::IMul32 || rhs_mul->GetOpcode() != IR::Opcode::IMul32) {
        return false;
    }
    const IR::U32 factor_b{lhs_mul->Arg(1)};
    if (factor_b.Resolve() != rhs_mul->Arg(1).Resolve()) {
        return false;
    }
    IR::Inst* const lhs_bfe{lhs_mul->Arg(0).TryInstRecursive()};
    IR::Inst* const rhs_bfe{rhs_mul->Arg(0).TryInstRecursive()};
    if (!lhs_bfe || !rhs_bfe) {
        return false;
    }
    if (lhs_bfe->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (rhs_bfe->GetOpcode() != IR::Opcode::BitFieldUExtract) {
        return false;
    }
    if (lhs_bfe->Arg(1) != IR::Value{16U} || lhs_bfe->Arg(2) != IR::Value{16U}) {
        return false;
    }
    if (rhs_bfe->Arg(1) != IR::Value{0U} || rhs_bfe->Arg(2) != IR::Value{16U}) {
        return false;
    }
    const IR::U32 factor_a{lhs_bfe->Arg(0)};
    if (factor_a.Resolve() != rhs_bfe->Arg(0).Resolve()) {
        return false;
    }
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    inst.ReplaceUsesWith(ir.IMul(factor_a, factor_b));
    return true;
}

template <typename T>
void FoldAdd(IR::Block& block, IR::Inst& inst) {
    if constexpr (std::is_same_v<T, uint32_t>) {
        if (inst.HasAssociatedPseudoOperation()) {
            const IR::Value lhs = inst.Arg(0).Resolve();
            const IR::Value rhs = inst.Arg(1).Resolve();
            if (lhs.IsImmediate() && rhs.IsImmediate()) {
                const uint32_t a = lhs.U32();
                const uint32_t b = rhs.U32();
                const uint64_t wide = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
                const uint32_t res = static_cast<uint32_t>(wide);
                const int32_t sa = static_cast<int32_t>(a);
                const int32_t sb = static_cast<int32_t>(b);
                const int32_t sr = static_cast<int32_t>(res);
                const bool carry = (wide >> 32) != 0;
                const bool ovf =
                    (sa >= 0 && sb >= 0 && sr < 0) || (sa < 0 && sb < 0 && sr >= 0);
                if (IR::Inst* c = inst.GetAssociatedPseudoOperation(IR::Opcode::GetCarryFromOp)) {
                    c->ReplaceUsesWith(IR::Value{carry});
                }
                if (IR::Inst* o =
                        inst.GetAssociatedPseudoOperation(IR::Opcode::GetOverflowFromOp)) {
                    o->ReplaceUsesWith(IR::Value{ovf});
                }
                ReplaceU32WithZeroSign(inst, res);
                return;
            }
            if ((lhs.IsImmediate() && lhs.U32() == 0U) || (rhs.IsImmediate() && rhs.U32() == 0U)) {
                if (IR::Inst* c = inst.GetAssociatedPseudoOperation(IR::Opcode::GetCarryFromOp)) {
                    c->ReplaceUsesWith(IR::Value{false});
                }
                if (IR::Inst* o =
                        inst.GetAssociatedPseudoOperation(IR::Opcode::GetOverflowFromOp)) {
                    o->ReplaceUsesWith(IR::Value{false});
                }
            }
            if (inst.HasAssociatedPseudoOperation()) {
                return;
            }
        }
    } else if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    if (!FoldCommutative<T>(inst, [](T a, T b) { return a + b; })) {
        return;
    }
    const IR::Value rhs{inst.Arg(1)};
    if (rhs.IsImmediate() && Arg<T>(rhs) == 0) {
        inst.ReplaceUsesWith(inst.Arg(0));
        return;
    }
    if constexpr (std::is_same_v<T, uint32_t>) {
        // IAdd32(ISub32(x, y), y) -> x and IAdd32(y, ISub32(x, y)) -> x
        const IR::Value a = inst.Arg(0).Resolve();
        const IR::Value b = inst.Arg(1).Resolve();
        if (IR::Inst* const ia = a.TryInstRecursive();
            ia && ia->GetOpcode() == IR::Opcode::ISub32 && ia->Arg(1).Resolve() == b &&
            !IsUndefValue(b)) {
            inst.ReplaceUsesWith(ia->Arg(0));
            return;
        }
        if (IR::Inst* const ib = b.TryInstRecursive();
            ib && ib->GetOpcode() == IR::Opcode::ISub32 && ib->Arg(1).Resolve() == a &&
            !IsUndefValue(a)) {
            inst.ReplaceUsesWith(ib->Arg(0));
            return;
        }
        if (FoldXmadMultiply(block, inst)) {
            return;
        }
        if (FoldXmadMultiplyAdd(block, inst)) {
            return;
        }
    }
}

bool SameCbufRead(IR::Inst* a, IR::Inst* b) {
    return a->GetOpcode() == IR::Opcode::GetCbufU32 &&
           b->GetOpcode() == IR::Opcode::GetCbufU32 && a->Arg(0) == b->Arg(0) &&
           a->Arg(1) == b->Arg(1);
}

void FoldISub32(IR::Inst& inst) {
    if (FoldWhenAllImmediates(inst, [](uint32_t a, uint32_t b) { return a - b; })) {
        return;
    }
    if (inst.HasAssociatedPseudoOperation()) {
        return;
    }
    const IR::Value lhs = inst.Arg(0).Resolve();
    const IR::Value rhs = inst.Arg(1).Resolve();
    if (rhs.IsImmediate()) {
        const uint32_t c = rhs.U32();
        if (c == 0U) {
            inst.ReplaceUsesWith(lhs);
            return;
        }
        // Canonicalize ISub32(x, c) -> IAdd32(x, -c) so downstream IAdd32 folding & reassociation fire.
        inst.ClearArgs();
        inst.ReplaceOpcode(IR::Opcode::IAdd32);
        inst.SetArg(0, lhs);
        inst.SetArg(1, IR::Value{0U - c});
        FoldCommutative<uint32_t>(inst, [](uint32_t a, uint32_t b) { return a + b; });
        if (inst.GetOpcode() == IR::Opcode::IAdd32 && inst.Arg(1).IsImmediate() &&
            inst.Arg(1).U32() == 0U) {
            inst.ReplaceUsesWith(inst.Arg(0));
        }
        return;
    }
    if (lhs.IsImmediate()) {
        return;
    }
    if (lhs == rhs && !IsUndefValue(lhs)) {
        inst.ReplaceUsesWith(IR::Value{uint32_t{0}});
        return;
    }
    // ISub32(IAdd32(x, y), y) -> x and ISub32(IAdd32(y, x), y) -> x
    if (IR::Inst* const lhs_inst = lhs.TryInstRecursive();
        lhs_inst && lhs_inst->GetOpcode() == IR::Opcode::IAdd32 && !IsUndefValue(rhs)) {
        if (lhs_inst->Arg(1).Resolve() == rhs) {
            inst.ReplaceUsesWith(lhs_inst->Arg(0));
            return;
        }
        if (lhs_inst->Arg(0).Resolve() == rhs) {
            inst.ReplaceUsesWith(lhs_inst->Arg(1));
            return;
        }
    }
    // ISub32 is generally used to subtract two constant buffers, compare and replace this with
    // zero if they equal.
    IR::Inst* op_a{inst.Arg(0).InstRecursive()};
    IR::Inst* op_b{inst.Arg(1).InstRecursive()};
    if (SameCbufRead(op_a, op_b)) {
        inst.ReplaceUsesWith(IR::Value{uint32_t{0}});
        return;
    }
    // (x + cbuf) - cbuf == x (note: subtraction is NOT commutative; cbuf - (x + cbuf) == -x).
    if (op_a->GetOpcode() == IR::Opcode::IAdd32 && op_b->GetOpcode() == IR::Opcode::GetCbufU32) {
        const IR::Value add_op_a{op_a->Arg(0).Resolve()};
        const IR::Value add_op_b{op_a->Arg(1).Resolve()};
        if (!add_op_b.IsImmediate() && SameCbufRead(add_op_b.InstRecursive(), op_b)) {
            inst.ReplaceUsesWith(add_op_a);
            return;
        }
        if (!add_op_a.IsImmediate() && SameCbufRead(add_op_a.InstRecursive(), op_b)) {
            inst.ReplaceUsesWith(add_op_b);
            return;
        }
    }
}

void FoldSelect(IR::Inst& inst) {
    const IR::Value cond{inst.Arg(0).Resolve()};
    const IR::Value tv{inst.Arg(1).Resolve()};
    const IR::Value fv{inst.Arg(2).Resolve()};
    if (cond.IsImmediate()) {
        inst.ReplaceUsesWith(cond.U1() ? tv : fv);
        return;
    }
    if (tv == fv && !IsUndefValue(tv)) {
        inst.ReplaceUsesWith(tv);
        return;
    }
    if (IR::Inst* const cond_inst = cond.TryInstRecursive();
        cond_inst && cond_inst->GetOpcode() == IR::Opcode::LogicalNot) {
        inst.SetArg(0, cond_inst->Arg(0));
        inst.SetArg(1, fv);
        inst.SetArg(2, tv);
        // Re-check SelectU1 simplifications after flipping condition.
    }
    if (inst.GetOpcode() == IR::Opcode::SelectU1) {
        const IR::Value c = inst.Arg(0).Resolve();
        const IR::Value a = inst.Arg(1).Resolve();
        const IR::Value b = inst.Arg(2).Resolve();
        if (a.IsImmediate() && b.IsImmediate()) {
            if (a.U1() && !b.U1()) {
                inst.ReplaceUsesWith(c);
                return;
            }
            if (!a.U1() && b.U1()) {
                inst.ClearArgs();
                inst.ReplaceOpcode(IR::Opcode::LogicalNot);
                inst.SetArg(0, c);
                return;
            }
        }
        if (a.IsImmediate() && a.U1()) {
            // SelectU1(c, true, b) -> LogicalOr(c, b)
            inst.ClearArgs();
            inst.ReplaceOpcode(IR::Opcode::LogicalOr);
            inst.SetArg(0, c);
            inst.SetArg(1, b);
            return;
        }
        if (b.IsImmediate() && !b.U1()) {
            // SelectU1(c, a, false) -> LogicalAnd(c, a)
            inst.ClearArgs();
            inst.ReplaceOpcode(IR::Opcode::LogicalAnd);
            inst.SetArg(0, c);
            inst.SetArg(1, a);
            return;
        }
    }
}

// Host arithmetic cannot model directed rounding or explicit denormal flushing.
bool CanFoldFloat(const IR::Inst& inst) {
    const IR::FpControl control = inst.Flags<IR::FpControl>();
    return (control.rounding == IR::FpRounding::DontCare || control.rounding == IR::FpRounding::RN) &&
           (control.fmz_mode == IR::FmzMode::DontCare || control.fmz_mode == IR::FmzMode::None);
}

bool FoldDerivativeYFromCorrection(IR::Inst& inst) {
    const IR::Value lhs_value{inst.Arg(0)};
    const IR::Value rhs_value{inst.Arg(1)};
    IR::Inst* const lhs_op{lhs_value.InstRecursive()};
    IR::Inst* const rhs_op{rhs_value.InstRecursive()};
    if (lhs_op->GetOpcode() == IR::Opcode::YDirection) {
        if (rhs_op->GetOpcode() != IR::Opcode::DPdyFine) {
            return false;
        }
        inst.ReplaceUsesWith(rhs_value);
        return true;
    }
    if (rhs_op->GetOpcode() != IR::Opcode::YDirection) {
        return false;
    }
    if (lhs_op->GetOpcode() != IR::Opcode::DPdyFine) {
        return false;
    }
    inst.ReplaceUsesWith(lhs_value);
    return true;
}

void FoldFPMul32(IR::Inst& inst) {
    if (CanFoldFloat(inst) && FoldWhenAllImmediates(inst, [](float a, float b) { return a * b; })) {
        return;
    }
    const IR::FpControl control{inst.Flags<IR::FpControl>()};
    if (control.no_contraction) {
        return;
    }
    // Fold interpolation operations
    const IR::Value lhs_value{inst.Arg(0)};
    const IR::Value rhs_value{inst.Arg(1)};
    if (lhs_value.IsImmediate() || rhs_value.IsImmediate()) {
        return;
    }
    if (FoldDerivativeYFromCorrection(inst)) {
        return;
    }
    IR::Inst* const lhs_op{lhs_value.InstRecursive()};
    IR::Inst* const rhs_op{rhs_value.InstRecursive()};
    if (lhs_op->GetOpcode() != IR::Opcode::FPMul32 ||
        rhs_op->GetOpcode() != IR::Opcode::FPRecip32) {
        return;
    }
    const IR::Value recip_source{rhs_op->Arg(0)};
    const IR::Value lhs_mul_source{lhs_op->Arg(1).Resolve()};
    if (recip_source.IsImmediate() || lhs_mul_source.IsImmediate()) {
        return;
    }
    IR::Inst* const attr_a{recip_source.InstRecursive()};
    IR::Inst* const attr_b{lhs_mul_source.InstRecursive()};
    if (attr_a->GetOpcode() != IR::Opcode::GetAttribute ||
        attr_b->GetOpcode() != IR::Opcode::GetAttribute) {
        return;
    }
    if (attr_a->Arg(0).Attribute() == attr_b->Arg(0).Attribute()) {
        inst.ReplaceUsesWith(lhs_op->Arg(0));
    }
}

void FoldLogicalAnd(IR::Inst& inst) {
    if (!FoldCommutative<bool>(inst, [](bool a, bool b) { return a && b; })) {
        return;
    }
    const IR::Value lhs{inst.Arg(0).Resolve()};
    const IR::Value rhs{inst.Arg(1).Resolve()};
    if (rhs.IsImmediate()) {
        if (rhs.U1()) {
            inst.ReplaceUsesWith(lhs);
        } else {
            inst.ReplaceUsesWith(IR::Value{false});
        }
        return;
    }
    if (lhs == rhs && !IsUndefValue(lhs)) {
        inst.ReplaceUsesWith(lhs);
        return;
    }
    if (IR::Inst* const il = lhs.TryInstRecursive();
        il && il->GetOpcode() == IR::Opcode::LogicalNot && il->Arg(0).Resolve() == rhs &&
        !IsUndefValue(rhs)) {
        inst.ReplaceUsesWith(IR::Value{false});
        return;
    }
    if (IR::Inst* const ir_i = rhs.TryInstRecursive();
        ir_i && ir_i->GetOpcode() == IR::Opcode::LogicalNot && ir_i->Arg(0).Resolve() == lhs &&
        !IsUndefValue(lhs)) {
        inst.ReplaceUsesWith(IR::Value{false});
    }
}

void FoldLogicalOr(IR::Inst& inst) {
    if (!FoldCommutative<bool>(inst, [](bool a, bool b) { return a || b; })) {
        return;
    }
    const IR::Value lhs{inst.Arg(0).Resolve()};
    const IR::Value rhs{inst.Arg(1).Resolve()};
    if (rhs.IsImmediate()) {
        if (rhs.U1()) {
            inst.ReplaceUsesWith(IR::Value{true});
        } else {
            inst.ReplaceUsesWith(lhs);
        }
        return;
    }
    if (lhs == rhs && !IsUndefValue(lhs)) {
        inst.ReplaceUsesWith(lhs);
        return;
    }
    if (IR::Inst* const il = lhs.TryInstRecursive();
        il && il->GetOpcode() == IR::Opcode::LogicalNot && il->Arg(0).Resolve() == rhs &&
        !IsUndefValue(rhs)) {
        inst.ReplaceUsesWith(IR::Value{true});
        return;
    }
    if (IR::Inst* const ir_i = rhs.TryInstRecursive();
        ir_i && ir_i->GetOpcode() == IR::Opcode::LogicalNot && ir_i->Arg(0).Resolve() == lhs &&
        !IsUndefValue(lhs)) {
        inst.ReplaceUsesWith(IR::Value{true});
    }
}

void FoldLogicalXor(IR::Inst& inst) {
    if (!FoldCommutative<bool>(inst, [](bool a, bool b) { return a != b; })) {
        return;
    }
    const IR::Value lhs{inst.Arg(0).Resolve()};
    const IR::Value rhs{inst.Arg(1).Resolve()};
    if (rhs.IsImmediate()) {
        if (!rhs.U1()) {
            inst.ReplaceUsesWith(lhs);
        } else {
            inst.ClearArgs();
            inst.ReplaceOpcode(IR::Opcode::LogicalNot);
            inst.SetArg(0, lhs);
        }
        return;
    }
    if (lhs == rhs && !IsUndefValue(lhs)) {
        inst.ReplaceUsesWith(IR::Value{false});
    }
}

void FoldLogicalNot(IR::Inst& inst) {
    // Do not invert LogicalNot(IntCompare) in-place: GPU backends already fold predicate
    // negation for free, and rewriting comparison opcodes triggers NVIDIA VK_ERROR_DEVICE_LOST
    // on TOTK world-load shaders.
    const IR::Value value{inst.Arg(0).Resolve()};
    if (value.IsImmediate()) {
        inst.ReplaceUsesWith(IR::Value{!value.U1()});
        return;
    }
    IR::Inst* const arg{value.InstRecursive()};
    if (arg->GetOpcode() == IR::Opcode::LogicalNot) {
        inst.ReplaceUsesWith(arg->Arg(0));
    }
}

void FoldIntCompare(IR::Inst& inst) {
    const IR::Opcode op = inst.GetOpcode();
    const IR::Value lhs = inst.Arg(0).Resolve();
    const IR::Value rhs = inst.Arg(1).Resolve();
    if (lhs.IsImmediate() && rhs.IsImmediate()) {
        const uint32_t ua = lhs.U32();
        const uint32_t ub = rhs.U32();
        const int32_t sa = static_cast<int32_t>(ua);
        const int32_t sb = static_cast<int32_t>(ub);
        bool r = false;
        switch (op) {
        case IR::Opcode::IEqual: r = ua == ub; break;
        case IR::Opcode::INotEqual: r = ua != ub; break;
        case IR::Opcode::SLessThan: r = sa < sb; break;
        case IR::Opcode::ULessThan: r = ua < ub; break;
        case IR::Opcode::SLessThanEqual: r = sa <= sb; break;
        case IR::Opcode::ULessThanEqual: r = ua <= ub; break;
        case IR::Opcode::SGreaterThan: r = sa > sb; break;
        case IR::Opcode::UGreaterThan: r = ua > ub; break;
        case IR::Opcode::SGreaterThanEqual: r = sa >= sb; break;
        case IR::Opcode::UGreaterThanEqual: r = ua >= ub; break;
        default: return;
        }
        inst.ReplaceUsesWith(IR::Value{r});
        return;
    }
    if (lhs == rhs && !IsUndefValue(lhs)) {
        const bool eq_true = op == IR::Opcode::IEqual || op == IR::Opcode::SLessThanEqual ||
                             op == IR::Opcode::ULessThanEqual ||
                             op == IR::Opcode::SGreaterThanEqual ||
                             op == IR::Opcode::UGreaterThanEqual;
        inst.ReplaceUsesWith(IR::Value{eq_true});
        return;
    }
    // Collapse Maxwell predicate-via-SelectU32 roundtrips:
    // IEqual/INotEqual(SelectU32(cond, k1, k2), k3) -> cond / !cond / true / false.
    if (op == IR::Opcode::IEqual || op == IR::Opcode::INotEqual) {
        IR::Value sel_val = lhs;
        IR::Value imm_val = rhs;
        if (lhs.IsImmediate() && !rhs.IsImmediate()) {
            std::swap(sel_val, imm_val);
        }
        if (imm_val.IsImmediate() && !sel_val.IsImmediate()) {
            IR::Inst* const sel = sel_val.TryInstRecursive();
            if (sel && sel->GetOpcode() == IR::Opcode::SelectU32 && sel->Arg(1).IsImmediate() &&
                sel->Arg(2).IsImmediate()) {
                const uint32_t k1 = sel->Arg(1).U32();
                const uint32_t k2 = sel->Arg(2).U32();
                const uint32_t k3 = imm_val.U32();
                const bool t_match = (op == IR::Opcode::IEqual) ? (k1 == k3) : (k1 != k3);
                const bool f_match = (op == IR::Opcode::IEqual) ? (k2 == k3) : (k2 != k3);
                if (t_match && f_match) {
                    inst.ReplaceUsesWith(IR::Value{true});
                } else if (!t_match && !f_match) {
                    inst.ReplaceUsesWith(IR::Value{false});
                } else if (t_match) {
                    inst.ReplaceUsesWith(sel->Arg(0));
                } else {
                    const IR::Value c = sel->Arg(0);
                    inst.ClearArgs();
                    inst.ReplaceOpcode(IR::Opcode::LogicalNot);
                    inst.SetArg(0, c);
                    FoldLogicalNot(inst);
                }
            }
        }
    }
}

template <IR::Opcode op, typename Dest, typename Source>
void FoldBitCast(IR::Inst& inst, IR::Opcode reverse) {
    const IR::Value value{inst.Arg(0)};
    if (value.IsImmediate()) {
        inst.ReplaceUsesWith(IR::Value{Common::BitCast<Dest>(Arg<Source>(value))});
        return;
    }
    IR::Inst* const arg_inst{value.InstRecursive()};
    if (arg_inst->GetOpcode() == reverse) {
        inst.ReplaceUsesWith(arg_inst->Arg(0));
        return;
    }
    if constexpr (op == IR::Opcode::BitCastF32U32) {
        if (arg_inst->GetOpcode() == IR::Opcode::GetCbufU32) {
            // Replace the bitcast with a typed constant buffer read
            inst.ReplaceOpcode(IR::Opcode::GetCbufF32);
            inst.SetArg(0, arg_inst->Arg(0));
            inst.SetArg(1, arg_inst->Arg(1));
            return;
        }
    }
    if constexpr (op == IR::Opcode::BitCastU32F32) {
        // Workaround for new NVIDIA driver bug, where:
        // uint attr = ftou(itof(gl_InstanceID));
        // always returned 0.
        // We can instead manually optimize this and work around the driver bug:
        // uint attr = uint(gl_InstanceID);
        if (arg_inst->GetOpcode() == IR::Opcode::GetAttribute) {
            const IR::Attribute attr{arg_inst->Arg(0).Attribute()};
            switch (attr) {
            case IR::Attribute::PrimitiveId:
            case IR::Attribute::InstanceId:
            case IR::Attribute::VertexId:
            case IR::Attribute::BaseVertex:
            case IR::Attribute::BaseInstance:
            case IR::Attribute::DrawID:
                break;
            default:
                return;
            }
            // Replace the bitcasts with an integer attribute get
            inst.ReplaceOpcode(IR::Opcode::GetAttributeU32);
            inst.SetArg(0, arg_inst->Arg(0));
            inst.SetArg(1, arg_inst->Arg(1));
            return;
        }
    }
}

void FoldInverseFunc(IR::Inst& inst, IR::Opcode reverse) {
    const IR::Value value{inst.Arg(0)};
    if (value.IsImmediate()) {
        return;
    }
    IR::Inst* const arg_inst{value.InstRecursive()};
    if (arg_inst->GetOpcode() == reverse) {
        inst.ReplaceUsesWith(arg_inst->Arg(0));
        return;
    }
}

template <typename Func, size_t... I>
IR::Value EvalImmediates(const IR::Inst& inst, Func&& func, std::index_sequence<I...>) {
    using Traits = LambdaTraits<decltype(func)>;
    return IR::Value{func(Arg<typename Traits::template ArgType<I>>(inst.Arg(I))...)};
}

std::optional<IR::Value> FoldCompositeExtractImpl(IR::Value inst_value, IR::Opcode insert,
                                                  IR::Opcode construct, uint32_t first_index) {
    IR::Inst* const inst{inst_value.InstRecursive()};
    if (inst->GetOpcode() == construct) {
        return inst->Arg(first_index);
    }
    if (inst->GetOpcode() != insert) {
        return std::nullopt;
    }
    IR::Value value_index{inst->Arg(2)};
    if (!value_index.IsImmediate()) {
        return std::nullopt;
    }
    const uint32_t second_index{value_index.U32()};
    if (first_index != second_index) {
        IR::Value value_composite{inst->Arg(0)};
        if (value_composite.IsImmediate()) {
            return std::nullopt;
        }
        return FoldCompositeExtractImpl(value_composite, insert, construct, first_index);
    }
    return inst->Arg(1);
}

void FoldCompositeExtract(IR::Inst& inst, IR::Opcode construct, IR::Opcode insert) {
    const IR::Value value_1{inst.Arg(0)};
    const IR::Value value_2{inst.Arg(1)};
    if (value_1.IsImmediate()) {
        return;
    }
    if (!value_2.IsImmediate()) {
        return;
    }
    const uint32_t first_index{value_2.U32()};
    const std::optional result{FoldCompositeExtractImpl(value_1, insert, construct, first_index)};
    if (!result) {
        return;
    }
    inst.ReplaceUsesWith(*result);
}

IR::Value GetThroughCast(IR::Value value, IR::Opcode expected_cast) {
    if (value.IsImmediate()) {
        return value;
    }
    IR::Inst* const inst{value.InstRecursive()};
    if (inst->GetOpcode() == expected_cast) {
        return inst->Arg(0).Resolve();
    }
    return value;
}

void FoldFSwizzleAdd(IR::Block& block, IR::Inst& inst) {
    const IR::Value swizzle{inst.Arg(2)};
    if (!swizzle.IsImmediate()) {
        return;
    }
    const IR::Value value_1{GetThroughCast(inst.Arg(0).Resolve(), IR::Opcode::BitCastF32U32)};
    const IR::Value value_2{GetThroughCast(inst.Arg(1).Resolve(), IR::Opcode::BitCastF32U32)};
    if (value_1.IsImmediate()) {
        return;
    }
    const uint32_t swizzle_value{swizzle.U32()};
    if (swizzle_value != 0x99 && swizzle_value != 0xA5) {
        return;
    }
    IR::Inst* const inst2{value_1.InstRecursive()};
    if (inst2->GetOpcode() != IR::Opcode::ShuffleButterfly) {
        return;
    }
    const IR::Value value_3{GetThroughCast(inst2->Arg(0).Resolve(), IR::Opcode::BitCastU32F32)};
    if (value_2 != value_3) {
        if (!value_2.IsImmediate() || !value_3.IsImmediate()) {
            return;
        }
        if (Common::BitCast<uint32_t>(value_2.F32()) != value_3.U32()) {
            return;
        }
    }
    const IR::Value index{inst2->Arg(1)};
    const IR::Value clamp{inst2->Arg(2)};
    const IR::Value segmentation_mask{inst2->Arg(3)};
    if (!index.IsImmediate() || !clamp.IsImmediate() || !segmentation_mask.IsImmediate()) {
        return;
    }
    if (clamp.U32() != 3 || segmentation_mask.U32() != 28) {
        return;
    }
    if (swizzle_value == 0x99) {
        // DPdxFine
        if (index.U32() == 1) {
            IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
            inst.ReplaceUsesWith(ir.DPdxFine(IR::F32{inst.Arg(1)}));
        }
    } else if (swizzle_value == 0xA5) {
        // DPdyFine
        if (index.U32() == 2) {
            IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
            inst.ReplaceUsesWith(ir.DPdyFine(IR::F32{inst.Arg(1)}));
        }
    }
}

bool CheckThroughShuffle(IR::Value input, IR::Value& result) {
    const IR::Value value_1{GetThroughCast(input.Resolve(), IR::Opcode::BitCastF32U32)};
    if (value_1.IsImmediate()) {
        return false;
    }
    IR::Inst* const inst2{value_1.InstRecursive()};
    if (inst2->GetOpcode() != IR::Opcode::ShuffleIndex) {
        return false;
    }
    const IR::Value index{inst2->Arg(1).Resolve()};
    const IR::Value clamp{inst2->Arg(2).Resolve()};
    const IR::Value segmentation_mask{inst2->Arg(3).Resolve()};
    if (!index.IsImmediate() || !clamp.IsImmediate() || !segmentation_mask.IsImmediate()) {
        return false;
    }
    if (index.U32() != 3 && clamp.U32() != 3) {
        return false;
    }
    result = GetThroughCast(inst2->Arg(0).Resolve(), IR::Opcode::BitCastU32F32);
    return true;
}

void ResolveMask(std::array<uint32_t, 4>& mask_results, IR::Value mask) {
    uint32_t value = mask.U32();
    for (size_t i = 0; i < 4; i++) {
        mask_results[i] = (value >> (i * 2)) & 0x3;
    }
}

bool FindGradient3DDerivatives(std::array<IR::Value, 3>& results, IR::Value coord) {
    if (coord.IsImmediate()) {
        return false;
    }
    IR::Inst* const inst = coord.InstRecursive();
    if (inst->GetOpcode() != IR::Opcode::FSwizzleAdd) {
        return false;
    }
    std::array<IR::Value, 3> temporary_values;
    IR::Value value_1 = inst->Arg(0).Resolve();
    IR::Value value_2 = inst->Arg(1).Resolve();
    IR::Value value_3 = inst->Arg(2).Resolve();
    std::array<uint32_t, 4> swizzles_mask_a{};
    std::array<uint32_t, 4> swizzles_mask_b{};
    ResolveMask(swizzles_mask_a, value_3);
    size_t coordinate_index = 0;
    const auto resolve_pending = [&](IR::Value resolve_v) {
        IR::Inst* const inst_r = resolve_v.InstRecursive();
        if (inst_r->GetOpcode() != IR::Opcode::FSwizzleAdd) {
            return false;
        }
        if (!CheckThroughShuffle(inst_r->Arg(0).Resolve(), temporary_values[1])) {
            return false;
        }
        if (!CheckThroughShuffle(inst_r->Arg(1).Resolve(), temporary_values[2])) {
            return false;
        }
        ResolveMask(swizzles_mask_b, inst_r->Arg(2).Resolve());
        return true;
    };
    if (value_1.IsImmediate() || value_2.IsImmediate()) {
        return false;
    }
    bool should_continue = false;
    if (resolve_pending(value_1)) {
        should_continue = CheckThroughShuffle(value_2, temporary_values[0]);
        coordinate_index = 0;
    }
    if (resolve_pending(value_2)) {
        should_continue = CheckThroughShuffle(value_1, temporary_values[0]);
        coordinate_index = 2;
    }
    if (!should_continue) {
        return false;
    }
    // figure which is which
    size_t zero_mask_a = 0;
    size_t zero_mask_b = 0;
    for (size_t i = 0; i < 4; i++) {
        if (swizzles_mask_a[i] == 2 || swizzles_mask_b[i] == 2) {
            // last operand can be inversed, we cannot determine a result.
            return false;
        }
        zero_mask_a |= static_cast<size_t>(swizzles_mask_a[i] == 3 ? 1 : 0) << i;
        zero_mask_b |= static_cast<size_t>(swizzles_mask_b[i] == 3 ? 1 : 0) << i;
    }
    static constexpr size_t ddx_pattern = 0b1010;
    static constexpr size_t ddx_pattern_inv = ~ddx_pattern & 0b00001111;
    if (std::popcount(zero_mask_a) != 2) {
        return false;
    }
    if (std::popcount(zero_mask_b) != 2) {
        return false;
    }
    if (zero_mask_a == zero_mask_b) {
        return false;
    }
    results[0] = temporary_values[coordinate_index];

    if (coordinate_index == 0) {
        if (zero_mask_b == ddx_pattern || zero_mask_b == ddx_pattern_inv) {
            results[1] = temporary_values[1];
            results[2] = temporary_values[2];
            return true;
        }
        results[2] = temporary_values[1];
        results[1] = temporary_values[2];
    } else {
        const auto assign_result = [&results](IR::Value temporary_value, size_t mask) {
            if (mask == ddx_pattern || mask == ddx_pattern_inv) {
                results[1] = temporary_value;
                return;
            }
            results[2] = temporary_value;
        };
        assign_result(temporary_values[1], zero_mask_b);
        assign_result(temporary_values[0], zero_mask_a);
    }

    return true;
}

void ConvertDerivatives(std::array<IR::Value, 3>& results, IR::IREmitter& ir) {
    for (size_t i = 0; i < 3; i++) {
        if (results[i].Type() == IR::Type::U32) {
            results[i] = results[i].IsImmediate() ? ir.Imm32(Common::BitCast<float>(results[i].U32()))
                                                  : ir.BitCast<IR::F32>(IR::U32(results[i]));
        }
    }
}

void FoldImageSampleImplicitLod(IR::Block& block, IR::Inst& inst) {
    IR::TextureInstInfo info = inst.Flags<IR::TextureInstInfo>();
    IR::Opcode orig_opcode = inst.GetOpcode();
    if (info.ndv_is_active == 0) {
        return;
    }
    if (info.type != TextureType::Color3D) {
        return;
    }
    const IR::Value handle{inst.Arg(0)};
    const IR::Value coords{inst.Arg(1)};
    const IR::Value bias_lc{inst.Arg(2)};
    const IR::Value offset{inst.Arg(3)};
    if (!offset.IsImmediate()) {
        return;
    }
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    IR::Inst* const inst2 = coords.InstRecursive();
    std::array<std::array<IR::Value, 3>, 3> results_matrix;
    for (size_t i = 0; i < 3; i++) {
        if (!FindGradient3DDerivatives(results_matrix[i], inst2->Arg(i).Resolve())) {
            return;
        }
        ConvertDerivatives(results_matrix[i], ir);
    }
    IR::F32 lod_clamp{};
    if (info.has_lod_clamp != 0) {
        if (!bias_lc.IsImmediate()) {
            lod_clamp = IR::F32{bias_lc.InstRecursive()->Arg(1).Resolve()};
        } else {
            lod_clamp = IR::F32{bias_lc};
        }
    }
    IR::Value new_coords =
        ir.CompositeConstruct(results_matrix[0][0], results_matrix[1][0], results_matrix[2][0]);
    IR::Value derivatives_1 = ir.CompositeConstruct(results_matrix[0][1], results_matrix[0][2],
                                                    results_matrix[1][1], results_matrix[1][2]);
    IR::Value derivatives_2 = ir.CompositeConstruct(results_matrix[2][1], results_matrix[2][2]);
    info.num_derivatives.Assign(3);
    IR::Value new_gradient_instruction =
        ir.ImageGradient(handle, new_coords, derivatives_1, derivatives_2, lod_clamp, info);
    IR::Inst* const new_inst = new_gradient_instruction.InstRecursive();
    if (orig_opcode == IR::Opcode::ImageSampleImplicitLod) {
        new_inst->ReplaceOpcode(IR::Opcode::ImageGradient);
    }
    inst.ReplaceUsesWith(new_gradient_instruction);
}

void FoldConstBuffer(Environment& env, IR::Block& block, IR::Inst& inst) {
    const IR::Value bank{inst.Arg(0)};
    const IR::Value offset{inst.Arg(1)};
    if (!bank.IsImmediate() || !offset.IsImmediate()) {
        return;
    }
    const uint32_t bank_value = bank.U32();
    const uint32_t offset_value = offset.U32();
    std::optional<ReplaceConstant> replacement = env.GetReplaceConstBuffer(bank_value, offset_value);
    if (!replacement) {
        return;
    }
    const auto new_attribute = [replacement]() {
        switch (*replacement) {
        case ReplaceConstant::BaseInstance:
            return IR::Attribute::BaseInstance;
        case ReplaceConstant::BaseVertex:
            return IR::Attribute::BaseVertex;
        case ReplaceConstant::DrawID:
            return IR::Attribute::DrawID;
        default:
            throw NotImplementedException("Not implemented replacement variable {}", *replacement);
        }
    }();
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    if (inst.GetOpcode() == IR::Opcode::GetCbufU32) {
        inst.ReplaceUsesWith(ir.GetAttributeU32(new_attribute));
    } else {
        inst.ReplaceUsesWith(ir.GetAttribute(new_attribute));
    }
}

void FoldDriverConstBuffer(Environment& env, IR::Block& block, IR::Inst& inst, uint32_t which_bank,
                           uint32_t offset_start = 0, uint32_t offset_end = std::numeric_limits<uint16_t>::max()) {
    const IR::Value bank{inst.Arg(0)};
    const IR::Value offset{inst.Arg(1)};
    if (!bank.IsImmediate() || !offset.IsImmediate()) {
        return;
    }
    const uint32_t bank_value = bank.U32();
    if (bank_value != which_bank) {
        return;
    }
    const uint32_t offset_value = offset.U32();
    if (offset_value < offset_start || offset_value >= offset_end) {
        return;
    }
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    if (inst.GetOpcode() == IR::Opcode::GetCbufU32) {
        inst.ReplaceUsesWith(IR::Value{env.ReadCbufValue(bank_value, offset_value)});
    } else {
        inst.ReplaceUsesWith(
            IR::Value{Common::BitCast<float>(env.ReadCbufValue(bank_value, offset_value))});
    }
}

// The index LDC computes from a register in segmented mode becomes an immediate here. The later
// passes and the backend index arrays of Info::MAX_CBUFS with it.
void CheckConstBufferIndex(const IR::Inst& inst) {
    const IR::Value index{inst.Arg(0)};
    if (index.IsImmediate() && index.U32() >= Info::MAX_CBUFS) {
        throw NotImplementedException("Constant buffer {} is out of bounds", index.U32());
    }
}

void ConstantPropagation(Environment& env, IR::Block& block, IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::GetRegister:
        return FoldGetRegister(inst);
    case IR::Opcode::GetPred:
        return FoldGetPred(inst);
    case IR::Opcode::IAdd32:
        return FoldAdd<uint32_t>(block, inst);
    case IR::Opcode::ISub32:
        return FoldISub32(inst);
    case IR::Opcode::IMul32:
        return FoldIMul32(inst);
    case IR::Opcode::INeg32:
        return FoldINeg32(inst);
    case IR::Opcode::IAbs32:
        return FoldIAbs32(inst);
    case IR::Opcode::ShiftLeftLogical32:
    case IR::Opcode::ShiftRightLogical32:
    case IR::Opcode::ShiftRightArithmetic32:
        return FoldShift32(inst);
    case IR::Opcode::SMin32:
        FoldWhenAllImmediates(inst, [](int32_t a, int32_t b) { return static_cast<uint32_t>(std::min(a, b)); });
        return;
    case IR::Opcode::UMin32:
        FoldWhenAllImmediates(inst, [](uint32_t a, uint32_t b) { return std::min(a, b); });
        return;
    case IR::Opcode::SMax32:
        FoldWhenAllImmediates(inst, [](int32_t a, int32_t b) { return static_cast<uint32_t>(std::max(a, b)); });
        return;
    case IR::Opcode::UMax32:
        FoldWhenAllImmediates(inst, [](uint32_t a, uint32_t b) { return std::max(a, b); });
        return;
    case IR::Opcode::BitCastF32U32:
        return FoldBitCast<IR::Opcode::BitCastF32U32, float, uint32_t>(inst, IR::Opcode::BitCastU32F32);
    case IR::Opcode::BitCastU32F32:
        return FoldBitCast<IR::Opcode::BitCastU32F32, uint32_t, float>(inst, IR::Opcode::BitCastF32U32);
    case IR::Opcode::IAdd64:
        return FoldAdd<uint64_t>(block, inst);
    case IR::Opcode::PackHalf2x16:
        return FoldInverseFunc(inst, IR::Opcode::UnpackHalf2x16);
    case IR::Opcode::UnpackHalf2x16:
        return FoldInverseFunc(inst, IR::Opcode::PackHalf2x16);
    case IR::Opcode::PackFloat2x16:
        return FoldInverseFunc(inst, IR::Opcode::UnpackFloat2x16);
    case IR::Opcode::UnpackFloat2x16:
        return FoldInverseFunc(inst, IR::Opcode::PackFloat2x16);
    case IR::Opcode::SelectU1:
    case IR::Opcode::SelectU8:
    case IR::Opcode::SelectU16:
    case IR::Opcode::SelectU32:
    case IR::Opcode::SelectU64:
    case IR::Opcode::SelectF16:
    case IR::Opcode::SelectF32:
    case IR::Opcode::SelectF64:
        return FoldSelect(inst);
    case IR::Opcode::FPNeg32:
        FoldWhenAllImmediates(inst, [](float a) { return -a; });
        return;
    case IR::Opcode::FPAdd32:
        // Adding +0 to -0 changes the sign bit. Only fold two known operands.
        if (CanFoldFloat(inst)) {
            FoldWhenAllImmediates(inst, [](float a, float b) { return a + b; });
        }
        return;
    case IR::Opcode::FPMul32:
        return FoldFPMul32(inst);
    case IR::Opcode::LogicalAnd:
        return FoldLogicalAnd(inst);
    case IR::Opcode::LogicalOr:
        return FoldLogicalOr(inst);
    case IR::Opcode::LogicalXor:
        return FoldLogicalXor(inst);
    case IR::Opcode::LogicalNot:
        return FoldLogicalNot(inst);
    case IR::Opcode::SLessThan:
    case IR::Opcode::ULessThan:
    case IR::Opcode::SLessThanEqual:
    case IR::Opcode::ULessThanEqual:
    case IR::Opcode::SGreaterThan:
    case IR::Opcode::UGreaterThan:
    case IR::Opcode::SGreaterThanEqual:
    case IR::Opcode::UGreaterThanEqual:
    case IR::Opcode::IEqual:
    case IR::Opcode::INotEqual:
        return FoldIntCompare(inst);
    case IR::Opcode::BitwiseAnd32:
    case IR::Opcode::BitwiseOr32:
    case IR::Opcode::BitwiseXor32:
        return FoldBitwise32(inst);
    case IR::Opcode::BitwiseNot32:
        return FoldBitwiseNot32(inst);
    case IR::Opcode::BitFieldUExtract:
        return FoldBitFieldExtract(inst, false);
    case IR::Opcode::BitFieldSExtract:
        return FoldBitFieldExtract(inst, true);
    case IR::Opcode::BitFieldInsert:
        return FoldBitFieldInsert(inst);
    case IR::Opcode::CompositeExtractU32x2:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructU32x2,
                                    IR::Opcode::CompositeInsertU32x2);
    case IR::Opcode::CompositeExtractU32x3:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructU32x3,
                                    IR::Opcode::CompositeInsertU32x3);
    case IR::Opcode::CompositeExtractU32x4:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructU32x4,
                                    IR::Opcode::CompositeInsertU32x4);
    case IR::Opcode::CompositeExtractF32x2:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructF32x2,
                                    IR::Opcode::CompositeInsertF32x2);
    case IR::Opcode::CompositeExtractF32x3:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructF32x3,
                                    IR::Opcode::CompositeInsertF32x3);
    case IR::Opcode::CompositeExtractF32x4:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructF32x4,
                                    IR::Opcode::CompositeInsertF32x4);
    case IR::Opcode::CompositeExtractF16x2:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructF16x2,
                                    IR::Opcode::CompositeInsertF16x2);
    case IR::Opcode::CompositeExtractF16x3:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructF16x3,
                                    IR::Opcode::CompositeInsertF16x3);
    case IR::Opcode::CompositeExtractF16x4:
        return FoldCompositeExtract(inst, IR::Opcode::CompositeConstructF16x4,
                                    IR::Opcode::CompositeInsertF16x4);
    case IR::Opcode::FSwizzleAdd:
        return FoldFSwizzleAdd(block, inst);
    case IR::Opcode::GetCbufU8:
    case IR::Opcode::GetCbufS8:
    case IR::Opcode::GetCbufU16:
    case IR::Opcode::GetCbufS16:
    case IR::Opcode::GetCbufU32x2:
        CheckConstBufferIndex(inst);
        break;
    case IR::Opcode::GetCbufF32:
    case IR::Opcode::GetCbufU32:
        CheckConstBufferIndex(inst);
        if (env.HasHLEMacroState()) {
            FoldConstBuffer(env, block, inst);
        }
        if (env.IsProprietaryDriver() && inst.GetOpcode() != IR::Opcode::Identity) {
            FoldDriverConstBuffer(env, block, inst, 1);
        }
        break;
    case IR::Opcode::BindlessImageSampleImplicitLod:
    case IR::Opcode::BoundImageSampleImplicitLod:
    case IR::Opcode::ImageSampleImplicitLod:
        FoldImageSampleImplicitLod(block, inst);
        break;
    default:
        break;
    }
}

} // Anonymous namespace

void ConstantPropagationPass(Environment& env, IR::Program& program) {
    const IR::BlockList::reverse_iterator end{program.post_order_blocks.rend()};
    for (IR::BlockList::reverse_iterator it = program.post_order_blocks.rbegin(); it != end; ++it) {
        IR::Block* const block{*it};
        for (IR::Inst& inst : block->Instructions()) {
            ConstantPropagation(env, *block, inst);
        }
    }
}

} // namespace Shader::Optimization
