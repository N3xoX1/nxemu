// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>
#include <optional>

#include "yuzu_common/common_types.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/opcodes.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class DestFormat : u64 {
    Invalid,
    I16,
    I32,
    I64,
};
enum class SrcFormat : u64 {
    Invalid,
    F16,
    F32,
    F64,
};
enum class Rounding : u64 {
    Round,
    Floor,
    Ceil,
    Trunc,
};

union F2I {
    u64 raw;
    BitField<0, 8, IR::Reg> dest_reg;
    BitField<8, 2, DestFormat> dest_format;
    BitField<10, 2, SrcFormat> src_format;
    BitField<12, 1, u64> is_signed;
    BitField<39, 2, Rounding> rounding;
    BitField<41, 1, u64> half;
    BitField<44, 1, u64> ftz;
    BitField<45, 1, u64> neg;
    BitField<47, 1, u64> cc;
    BitField<49, 1, u64> abs;
};

size_t BitSize(DestFormat dest_format) {
    switch (dest_format) {
    case DestFormat::I16:
        return 16;
    case DestFormat::I32:
        return 32;
    case DestFormat::I64:
        return 64;
    default:
        throw NotImplementedException("Invalid destination format {}", dest_format);
    }
}

std::pair<f64, f64> ClampBounds(DestFormat format, bool is_signed) {
    if (is_signed) {
        switch (format) {
        case DestFormat::I16:
            return {static_cast<f64>(std::numeric_limits<s16>::max()),
                    static_cast<f64>(std::numeric_limits<s16>::min())};
        case DestFormat::I32:
            return {static_cast<f64>(std::numeric_limits<s32>::max()),
                    static_cast<f64>(std::numeric_limits<s32>::min())};
        case DestFormat::I64:
            return {static_cast<f64>(std::numeric_limits<s64>::max()),
                    static_cast<f64>(std::numeric_limits<s64>::min())};
        default:
            break;
        }
    } else {
        switch (format) {
        case DestFormat::I16:
            return {static_cast<f64>(std::numeric_limits<u16>::max()),
                    static_cast<f64>(std::numeric_limits<u16>::min())};
        case DestFormat::I32:
            return {static_cast<f64>(std::numeric_limits<u32>::max()),
                    static_cast<f64>(std::numeric_limits<u32>::min())};
        case DestFormat::I64:
            return {static_cast<f64>(std::numeric_limits<u64>::max()),
                    static_cast<f64>(std::numeric_limits<u64>::min())};
        default:
            break;
        }
    }
    throw NotImplementedException("Invalid destination format {}", format);
}

void TranslateF2I(TranslatorVisitor& v, u64 insn, const IR::F16F32F64& src_a) {
    // F2I is used to convert from a floating point value to an integer
    const F2I f2i{insn};

    const bool denorm_cares{f2i.src_format != SrcFormat::F16 && f2i.src_format != SrcFormat::F64 &&
                            f2i.dest_format != DestFormat::I64};
    IR::FmzMode fmz_mode{IR::FmzMode::DontCare};
    if (denorm_cares) {
        fmz_mode = f2i.ftz != 0 ? IR::FmzMode::FTZ : IR::FmzMode::None;
    }
    const IR::FpControl fp_control{
        .no_contraction = true,
        .rounding = IR::FpRounding::DontCare,
        .fmz_mode = fmz_mode,
    };
    const IR::F16F32F64 op_a{v.ir.FPAbsNeg(src_a, f2i.abs != 0, f2i.neg != 0)};
    const IR::F16F32F64 rounded_value{[&] {
        switch (f2i.rounding) {
        case Rounding::Round:
            return v.ir.FPRoundEven(op_a, fp_control);
        case Rounding::Floor:
            return v.ir.FPFloor(op_a, fp_control);
        case Rounding::Ceil:
            return v.ir.FPCeil(op_a, fp_control);
        case Rounding::Trunc:
            return v.ir.FPTrunc(op_a, fp_control);
        default:
            throw NotImplementedException("Invalid F2I rounding {}", f2i.rounding.Value());
        }
    }()};
    const bool is_signed{f2i.is_signed != 0};
    const auto [max_bound, min_bound] = ClampBounds(f2i.dest_format, is_signed);
    // Set when the operand is compared with a 32-bit or 64-bit limit before the clamp: the
    // limit's saturated result is selected after the conversion.
    std::optional<IR::U1> at_limit;
    // Clamps a float32 operand. The 32-bit and 64-bit bounds as float32 round up to 2^31, 2^32,
    // 2^63 or 2^64, which the conversion can't take: an operand at or above that limit, or NaN,
    // is replaced by 0, the clamp's upper bound is the largest float32 below the limit, and the
    // limit's saturated result is selected after the conversion.
    const auto clamp_f32 = [&](IR::F32 value) -> IR::F32 {
        const IR::F32 min_val{v.ir.Imm32(static_cast<f32>(min_bound))};
        if (f2i.dest_format == DestFormat::I16) {
            const IR::F32 safe_value{v.ir.Select(v.ir.FPIsNan(value), min_val, value)};
            return v.ir.FPClamp(safe_value, min_val, v.ir.Imm32(static_cast<f32>(max_bound)));
        }
        const bool is_64{f2i.dest_format == DestFormat::I64};
        const f32 limit{is_64 ? (is_signed ? 0x1p63f : 0x1p64f) : (is_signed ? 0x1p31f : 0x1p32f)};
        const f32 below_limit{is_64 ? (is_signed ? 0x1.fffffep62f : 0x1.fffffep63f)
                                    : (is_signed ? 0x1.fffffep30f : 0x1.fffffep31f)};
        at_limit = v.ir.FPGreaterThanEqual(value, v.ir.Imm32(limit));
        const IR::U1 replaced{v.ir.LogicalOr(v.ir.FPIsNan(value), *at_limit)};
        const IR::F32 safe_value{v.ir.Select(replaced, v.ir.Imm32(0.0f), value)};
        return v.ir.FPClamp(safe_value, min_val, v.ir.Imm32(below_limit));
    };

    IR::F16F32F64 intermediate;
    switch (f2i.src_format) {
    case SrcFormat::F16:
        // Clamped as float32, which holds every float16 exactly: as float16, the 32-bit and
        // 64-bit bounds and u16 max are infinity, and s16 max rounds up to 32768.
        intermediate = clamp_f32(v.ir.FPConvert(32, IR::F16{rounded_value}));
        break;
    case SrcFormat::F32:
        intermediate = clamp_f32(IR::F32{rounded_value});
        break;
    case SrcFormat::F64: {
        // NaN is replaced before the clamp, which is undefined for it. So is an operand at or
        // above a 32-bit or 64-bit limit: the 64-bit bounds as doubles are 2^63 and 2^64, and with
        // float64 lowered to float32 the 32-bit bounds become 2^31 and 2^32, which the conversion
        // can't take. The rounded operand is an integer, so below the limit the upper bound only
        // has to stay at or above it; the limit's saturated result is selected after the
        // conversion.
        const IR::F64 rounded{rounded_value};
        IR::U1 replaced{v.ir.FPIsNan(rounded)};
        f64 max_value{max_bound};
        if (f2i.dest_format != DestFormat::I16) {
            const bool is_64{f2i.dest_format == DestFormat::I64};
            const f64 limit{is_64 ? (is_signed ? 0x1p63 : 0x1p64)
                                  : (is_signed ? 0x1p31 : 0x1p32)};
            at_limit = v.ir.FPGreaterThanEqual(rounded, v.ir.Imm64(limit));
            replaced = v.ir.LogicalOr(replaced, *at_limit);
            if (is_64) {
                max_value = is_signed ? 0x1.fffffffffffffp62 : 0x1.fffffffffffffp63;
            }
        }
        const IR::F64 in_range{v.ir.Select(replaced, v.ir.Imm64(0.0), rounded)};
        intermediate = v.ir.FPClamp(in_range, v.ir.Imm64(min_bound), v.ir.Imm64(max_value));
        break;
    }
    default:
        throw NotImplementedException("Invalid destination format {}", f2i.dest_format.Value());
    }

    const size_t bitsize{std::max<size_t>(32, BitSize(f2i.dest_format))};
    IR::U16U32U64 result{v.ir.ConvertFToI(bitsize, is_signed, intermediate)};
    if (at_limit) {
        if (bitsize == 64) {
            const u64 saturated{is_signed ? static_cast<u64>(std::numeric_limits<s64>::max())
                                          : std::numeric_limits<u64>::max()};
            result = IR::U64{v.ir.Select(*at_limit, v.ir.Imm64(saturated), result)};
        } else {
            const u32 saturated{is_signed ? static_cast<u32>(std::numeric_limits<s32>::max())
                                          : std::numeric_limits<u32>::max()};
            result = IR::U32{v.ir.Select(*at_limit, v.ir.Imm32(saturated), result)};
        }
    }

    bool handled_special_case = false;
    const bool special_nan_cases =
        (f2i.src_format == SrcFormat::F64) != (f2i.dest_format == DestFormat::I64);
    if (special_nan_cases) {
        if (f2i.dest_format == DestFormat::I32) {
            constexpr u32 nan_value = 0x8000'0000U;
            handled_special_case = true;
            result = IR::U32{v.ir.Select(v.ir.FPIsNan(op_a), v.ir.Imm32(nan_value), result)};
        } else if (f2i.dest_format == DestFormat::I64) {
            constexpr u64 nan_value = 0x8000'0000'0000'0000ULL;
            handled_special_case = true;
            result = IR::U64{v.ir.Select(v.ir.FPIsNan(op_a), v.ir.Imm64(nan_value), result)};
        }
    }
    if (!handled_special_case && is_signed) {
        if (bitsize != 64) {
            result = IR::U32{v.ir.Select(v.ir.FPIsNan(op_a), v.ir.Imm32(0U), result)};
        } else {
            result = IR::U64{v.ir.Select(v.ir.FPIsNan(op_a), v.ir.Imm64(u64{0}), result)};
        }
    }

    if (bitsize == 64) {
        v.L(f2i.dest_reg, result);
    } else {
        v.X(f2i.dest_reg, result);
    }

    if (f2i.cc != 0) {
        throw NotImplementedException("F2I CC");
    }
}
} // Anonymous namespace

void TranslatorVisitor::F2I_reg(u64 insn) {
    union {
        u64 raw;
        F2I base;
        BitField<20, 8, IR::Reg> src_reg;
    } const f2i{insn};

    const IR::F16F32F64 op_a{[&]() -> IR::F16F32F64 {
        switch (f2i.base.src_format) {
        case SrcFormat::F16:
            return IR::F16{ir.CompositeExtract(ir.UnpackFloat2x16(X(f2i.src_reg)), f2i.base.half)};
        case SrcFormat::F32:
            return F(f2i.src_reg);
        case SrcFormat::F64:
            return ir.PackDouble2x32(ir.CompositeConstruct(X(f2i.src_reg), X(f2i.src_reg + 1)));
        default:
            throw NotImplementedException("Invalid F2I source format {}",
                                          f2i.base.src_format.Value());
        }
    }()};
    TranslateF2I(*this, insn, op_a);
}

void TranslatorVisitor::F2I_cbuf(u64 insn) {
    const F2I f2i{insn};
    const IR::F16F32F64 op_a{[&]() -> IR::F16F32F64 {
        switch (f2i.src_format) {
        case SrcFormat::F16:
            return IR::F16{ir.CompositeExtract(ir.UnpackFloat2x16(GetCbuf(insn)), f2i.half)};
        case SrcFormat::F32:
            return GetFloatCbuf(insn);
        case SrcFormat::F64:
            return GetDoubleCbuf(insn);
        default:
            throw NotImplementedException("Invalid F2I source format {}", f2i.src_format.Value());
        }
    }()};
    TranslateF2I(*this, insn, op_a);
}

void TranslatorVisitor::F2I_imm(u64) {
    throw NotImplementedException("{}", Opcode::F2I_imm);
}

} // namespace Shader::Maxwell
