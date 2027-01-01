// SPDX-License-Identifier: GPL-2.0-or-later
// Runs a translated Maxwell instruction under SPIR-V's rules: a shift by the operand width or more
// gives poison, and only a select may discard a poison value. A float to integer conversion of a
// value the integer can't hold (NaN included) and a clamp of NaN are poison too.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace EdgeCases {
namespace IR = Shader::IR;
using Shader::Maxwell::TranslatorVisitor;

class Environment final : public Shader::Environment {
public:
    uint64_t ReadInstruction(uint32_t) override {
        return 0;
    }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(uint32_t) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
        return Shader::TexturePixelFormat::R32_UINT;
    }
    bool IsTexturePixelFormatInteger(uint32_t) override {
        return true;
    }
    uint32_t ReadViewportTransformState() override {
        return 1;
    }
    uint32_t TextureBoundBuffer() const override {
        return 0;
    }
    uint32_t LocalMemorySize() const override {
        return 0;
    }
    uint32_t SharedMemorySize() const override {
        return 0;
    }
    std::array<uint32_t, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
        return {};
    }
    void Dump(uint64_t, uint64_t) override {}
};

inline unsigned failures{};
inline bool Check(bool ok, const std::string& label) {
    if (!ok && ++failures <= 20) {
        std::fprintf(stderr, "FAIL: %s\n", label.c_str());
    }
    return ok;
}

inline int Finish(const char* summary) {
    if (failures != 0) {
        std::fprintf(stderr, "%u failures\n", failures);
        return 1;
    }
    std::puts(summary);
    return 0;
}

using Handler = void (TranslatorVisitor::*)(uint64_t);

struct Translation {
    Shader::ObjectPool<IR::Inst> pool{64};
    IR::Block block{pool};
    IR::Program program;
    Environment env;

    Translation(Handler handler, uint64_t word) {
        TranslatorVisitor visitor{env, block};
        (visitor.*handler)(word);
        program.blocks.push_back(&block);
        program.post_order_blocks.push_back(&block);
    }

    void Fold() {
        Shader::Optimization::ConstantPropagationPass(env, program);
    }

    // Constant folding must leave no min or max of two immediates: a shift amount left behind one
    // keeps the shift itself from folding.
    bool HasFoldableMinMax() const {
        for (const IR::Inst& inst : block.Instructions()) {
            const IR::Opcode op{inst.GetOpcode()};
            const bool min_max{op == IR::Opcode::SMin32 || op == IR::Opcode::UMin32 ||
                               op == IR::Opcode::SMax32 || op == IR::Opcode::UMax32};
            if (min_max && inst.AreAllArgsImmediates()) {
                return true;
            }
        }
        return false;
    }

    bool Has(IR::Opcode opcode) const {
        return std::ranges::any_of(block.Instructions(), [&](const IR::Inst& inst) {
            return inst.GetOpcode() == opcode;
        });
    }
};

// A translation that throws is a failure of the form being checked, not of the whole test.
inline std::unique_ptr<Translation> Translate(Handler handler, uint64_t word, bool fold,
                                              const std::string& form) {
    try {
        std::unique_ptr<Translation> translation{std::make_unique<Translation>(handler, word)};
        if (fold) {
            translation->Fold();
        }
        return translation;
    } catch (const std::exception& e) {
        char text[64];
        std::snprintf(text, sizeof(text),
                      " %016llx threw: ", static_cast<unsigned long long>(word));
        Check(false, form + text + e.what());
        return nullptr;
    }
}

inline double HalfToDouble(uint16_t h) {
    const int exponent{(h >> 10) & 0x1f};
    const int mantissa{h & 0x3ff};
    const double sign{(h & 0x8000) != 0 ? -1.0 : 1.0};
    if (exponent == 0x1f) {
        return mantissa != 0 ? std::nan("") : sign * HUGE_VAL;
    }
    if (exponent == 0) {
        return sign * std::ldexp(mantissa, -24);
    }
    return sign * std::ldexp(1024 + mantissa, exponent - 25);
}

// Rounds value + tail to the nearest half, ties to even. The tail only breaks exact ties: it is
// far below half a step of the half.
inline uint16_t DoubleToHalf(double value, double tail = 0.0) {
    if (std::isnan(value)) {
        return 0x7e00;
    }
    const uint16_t sign{static_cast<uint16_t>(std::signbit(value) ? 0x8000 : 0)};
    const double magnitude{std::fabs(value)};
    const double magnitude_tail{std::signbit(value) ? -tail : tail};
    if (std::isinf(magnitude) || magnitude == 0) {
        return sign | (magnitude == 0 ? 0 : 0x7c00);
    }
    int exponent;
    std::frexp(magnitude, &exponent);
    const int step{std::max(exponent - 11, -24)};
    const double scaled{std::ldexp(magnitude, -step)};
    double steps{std::floor(scaled)};
    const double fraction{scaled - steps};
    const bool odd{std::fmod(steps, 2.0) != 0};
    if (fraction > 0.5 ||
        (fraction == 0.5 && (magnitude_tail > 0 || (magnitude_tail == 0 && odd)))) {
        steps += 1;
    }
    const double rounded{std::ldexp(steps, step)};
    if (rounded > 65504.0) {
        return sign | 0x7c00;
    }
    if (rounded < std::ldexp(1.0, -14)) {
        return sign | static_cast<uint16_t>(std::ldexp(rounded, 24));
    }
    int rounded_exponent;
    const double significand{std::frexp(rounded, &rounded_exponent)};
    const int mantissa{static_cast<int>((significand * 2 - 1) * 1024)};
    return sign | static_cast<uint16_t>(((rounded_exponent + 14) << 10) | mantissa);
}

// PTX mul.rn.f16 and fma.rn.f16. A product of halves is exact in a double; TwoSum recovers what
// the sum drops so the fma rounds once.
inline uint16_t HalfMul(uint16_t a, uint16_t b) {
    return DoubleToHalf(HalfToDouble(a) * HalfToDouble(b));
}

inline uint16_t HalfFma(uint16_t a, uint16_t b, uint16_t c) {
    const double product{HalfToDouble(a) * HalfToDouble(b)};
    const double addend{HalfToDouble(c)};
    const double sum{product + addend};
    if (!std::isfinite(sum) || !std::isfinite(product)) {
        return DoubleToHalf(sum);
    }
    const double addend_part{sum - product};
    const double lost{(product - (sum - addend_part)) + (addend - addend_part)};
    return DoubleToHalf(sum, lost);
}

inline bool IsHalfNan(uint16_t h) {
    return (h & 0x7c00) == 0x7c00 && (h & 0x3ff) != 0;
}

inline uint16_t HalfFromFloat(float value) {
    return DoubleToHalf(value);
}

inline float FloatFromHalf(uint16_t h) {
    return static_cast<float>(HalfToDouble(h));
}

struct Value {
    uint64_t bits;
    bool poison;
};

struct Outputs {
    std::optional<IR::Reg> dest_reg;
    Value dest{};
    // The second register of a 64-bit result
    std::optional<IR::Reg> dest_reg_hi;
    Value dest_hi{};
};

struct Inputs {
    std::array<uint32_t, 256> regs{};
    uint32_t cbuf{};
    // When set, a constant buffer read takes the word at its byte offset from here instead
    std::optional<std::unordered_map<uint32_t, uint32_t>> cbuf_words;
};

// The block flattened once, so many inputs evaluate quickly. Composites are packed into the bits
// of one value: U32x2 as low | high << 32, F16x2 as low | high << 16.
class Evaluator {
public:
    explicit Evaluator(const IR::Block& block) {
        std::unordered_map<const IR::Inst*, size_t> index;
        for (const IR::Inst& inst : block.Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::Identity) {
                continue;
            }
            Step step{inst.GetOpcode()};
            for (size_t i = 0; i < inst.NumArgs(); ++i) {
                const IR::Value arg{inst.Arg(i).Resolve()};
                if (arg.Type() == IR::Type::Reg) {
                    step.reg = arg.Reg();
                } else if (arg.IsImmediate()) {
                    step.args.push_back({Immediate(arg)});
                } else {
                    step.args.push_back({0, index.at(arg.Inst())});
                }
            }
            index.emplace(&inst, steps.size());
            steps.push_back(step);
        }
        values.resize(steps.size());
    }

    Outputs Run(const Inputs& in) {
        Outputs out;
        for (size_t s = 0; s < steps.size(); ++s) {
            const Step& step{steps[s]};
            const auto arg{[&](size_t i) {
                const Operand& op{step.args.at(i)};
                return op.inst ? values[*op.inst] : Value{op.imm, false};
            }};
            const auto bits{[&](size_t i) { return arg(i).bits; }};
            const auto u32_arg{[&](size_t i) { return static_cast<uint32_t>(bits(i)); }};
            const auto u16_arg{[&](size_t i) { return static_cast<uint16_t>(bits(i)); }};
            const auto f32_arg{[&](size_t i) { return std::bit_cast<float>(u32_arg(i)); }};
            const auto f32_bits{[](float value) { return uint64_t{std::bit_cast<uint32_t>(value)}; }};
            const auto f64_arg{[&](size_t i) { return std::bit_cast<double>(bits(i)); }};
            const auto f64_bits{[](double value) { return std::bit_cast<uint64_t>(value); }};
            // The operand of a float instruction of the given width, as a double (exact)
            const auto float_arg{[&](size_t i, int width) -> double {
                return width == 16 ? FloatFromHalf(u16_arg(i))
                                   : width == 32 ? f32_arg(i) : f64_arg(i);
            }};
            const auto float_bits{[&](double value, int width) -> uint64_t {
                return width == 16 ? HalfFromFloat(static_cast<float>(value))
                                   : width == 32 ? f32_bits(static_cast<float>(value))
                                                 : f64_bits(value);
            }};
            const bool any_poison{std::ranges::any_of(
                step.args, [&](const Operand& op) { return op.inst && values[*op.inst].poison; })};
            Value result{0, any_poison};
            // OpConvertFToS/U: undefined unless the value truncated toward zero fits
            const auto convert{[&](int src_width, bool is_signed, int dest_width) {
                const double value{std::trunc(float_arg(0, src_width))};
                const double min{is_signed ? -std::ldexp(1.0, dest_width - 1) : 0.0};
                const double limit{std::ldexp(1.0, is_signed ? dest_width - 1 : dest_width)};
                if (std::isnan(value) || value < min || value >= limit) {
                    result.poison = true;
                    return;
                }
                const uint64_t mask{dest_width == 64 ? ~uint64_t{0} : (uint64_t{1} << dest_width) - 1};
                result.bits = (is_signed ? static_cast<uint64_t>(static_cast<int64_t>(value))
                                         : static_cast<uint64_t>(value)) &
                              mask;
            }};
            switch (step.opcode) {
            case IR::Opcode::GetRegister:
                result = {step.reg == IR::Reg::RZ ? 0U : in.regs[static_cast<size_t>(step.reg)],
                          false};
                break;
            case IR::Opcode::GetCbufU32:
                if (in.cbuf_words) {
                    const auto word{in.cbuf_words->find(u32_arg(1))};
                    result = {word != in.cbuf_words->end() ? word->second : 0U, false};
                } else {
                    result = {in.cbuf, false};
                }
                break;
            case IR::Opcode::SetRegister:
                if (out.dest_reg) {
                    Check(!out.dest_reg_hi, "at most two registers written");
                    out.dest_reg_hi = step.reg;
                    out.dest_hi = arg(0);
                    break;
                }
                out.dest_reg = step.reg;
                out.dest = arg(0);
                break;
            case IR::Opcode::SelectU1:
            case IR::Opcode::SelectU32:
            case IR::Opcode::SelectU64:
            case IR::Opcode::SelectF16:
            case IR::Opcode::SelectF32:
            case IR::Opcode::SelectF64: {
                // A select discards the poison of the value it does not pick.
                const Value picked{bits(0) != 0 ? arg(1) : arg(2)};
                result = {picked.bits, arg(0).poison || picked.poison};
                break;
            }
            case IR::Opcode::LogicalOr:
                result.bits = (bits(0) | bits(1)) != 0;
                break;
            case IR::Opcode::BitwiseAnd32:
                result.bits = u32_arg(0) & u32_arg(1);
                break;
            case IR::Opcode::IAdd32:
                result.bits = static_cast<uint32_t>(u32_arg(0) + u32_arg(1));
                break;
            case IR::Opcode::ISub32:
                result.bits = static_cast<uint32_t>(u32_arg(0) - u32_arg(1));
                break;
            case IR::Opcode::IMul32:
                result.bits = static_cast<uint32_t>(u32_arg(0) * u32_arg(1));
                break;
            case IR::Opcode::INeg32:
                result.bits = static_cast<uint32_t>(0U - u32_arg(0));
                break;
            case IR::Opcode::UMin32:
                result.bits = std::min(u32_arg(0), u32_arg(1));
                break;
            case IR::Opcode::SLessThan:
                result.bits = static_cast<int32_t>(u32_arg(0)) < static_cast<int32_t>(u32_arg(1));
                break;
            case IR::Opcode::ULessThan:
                result.bits = u32_arg(0) < u32_arg(1);
                break;
            case IR::Opcode::BitReverse32: {
                uint32_t reversed{};
                for (uint32_t bit = 0; bit < 32; ++bit) {
                    reversed |= ((u32_arg(0) >> bit) & 1) << (31 - bit);
                }
                result.bits = reversed;
                break;
            }
            case IR::Opcode::ShiftLeftLogical32:
            case IR::Opcode::ShiftRightLogical32:
            case IR::Opcode::ShiftRightArithmetic32: {
                const uint32_t base{u32_arg(0)};
                const uint32_t shift{u32_arg(1)};
                if (shift >= 32) {
                    result.poison = true;
                } else if (step.opcode == IR::Opcode::ShiftLeftLogical32) {
                    result.bits = static_cast<uint32_t>(base << shift);
                } else if (step.opcode == IR::Opcode::ShiftRightLogical32) {
                    result.bits = base >> shift;
                } else {
                    result.bits = static_cast<uint32_t>(static_cast<int32_t>(base) >> shift);
                }
                break;
            }
            case IR::Opcode::ShiftLeftLogical64:
            case IR::Opcode::ShiftRightLogical64:
            case IR::Opcode::ShiftRightArithmetic64: {
                const uint64_t base{bits(0)};
                const uint32_t shift{u32_arg(1)};
                if (shift >= 64) {
                    result.poison = true;
                } else if (step.opcode == IR::Opcode::ShiftLeftLogical64) {
                    result.bits = base << shift;
                } else if (step.opcode == IR::Opcode::ShiftRightLogical64) {
                    result.bits = base >> shift;
                } else {
                    result.bits = static_cast<uint64_t>(static_cast<int64_t>(base) >> shift);
                }
                break;
            }
            case IR::Opcode::CompositeConstructU32x2:
                result.bits = bits(0) | (bits(1) << 32);
                break;
            case IR::Opcode::CompositeExtractU32x2:
                result.bits = static_cast<uint32_t>(bits(0) >> (32 * bits(1)));
                break;
            case IR::Opcode::PackUint2x32:
            case IR::Opcode::UnpackUint2x32:
            case IR::Opcode::PackFloat2x16:
            case IR::Opcode::UnpackFloat2x16:
            case IR::Opcode::BitCastF32U32:
            case IR::Opcode::BitCastU32F32:
                result.bits = bits(0);
                break;
            case IR::Opcode::CompositeConstructF16x2:
                result.bits = u16_arg(0) | (uint64_t{u16_arg(1)} << 16);
                break;
            case IR::Opcode::CompositeExtractF16x2:
                result.bits = static_cast<uint16_t>(bits(0) >> (16 * bits(1)));
                break;
            case IR::Opcode::CompositeInsertF16x2: {
                const uint64_t shift{16 * bits(2)};
                result.bits = (bits(0) & ~(uint64_t{0xffff} << shift)) | (uint64_t{u16_arg(1)} << shift);
                break;
            }
            case IR::Opcode::ConvertF32F16:
                result.bits = f32_bits(FloatFromHalf(u16_arg(0)));
                break;
            case IR::Opcode::ConvertF16F32:
                result.bits = HalfFromFloat(f32_arg(0));
                break;
            case IR::Opcode::FPAbs16:
                result.bits = u16_arg(0) & 0x7fff;
                break;
            case IR::Opcode::FPNeg16:
                result.bits = u16_arg(0) ^ 0x8000;
                break;
            case IR::Opcode::FPAbs32:
                result.bits = u32_arg(0) & 0x7fffffffU;
                break;
            case IR::Opcode::FPNeg32:
                result.bits = u32_arg(0) ^ 0x80000000U;
                break;
            case IR::Opcode::FPMul16:
                result.bits = HalfMul(u16_arg(0), u16_arg(1));
                break;
            // Vulkan also allows an unfused fma; these tests evaluate the fused one.
            case IR::Opcode::FPFma16:
                result.bits = HalfFma(u16_arg(0), u16_arg(1), u16_arg(2));
                break;
            case IR::Opcode::FPMul32:
                result.bits = f32_bits(f32_arg(0) * f32_arg(1));
                break;
            case IR::Opcode::FPFma32:
                result.bits = f32_bits(std::fma(f32_arg(0), f32_arg(1), f32_arg(2)));
                break;
            case IR::Opcode::FPSaturate16:
                result.bits = HalfFromFloat(Saturate(FloatFromHalf(u16_arg(0))));
                break;
            case IR::Opcode::FPSaturate32:
                result.bits = f32_bits(Saturate(f32_arg(0)));
                break;
            case IR::Opcode::FPOrdEqual16:
                result.bits = FloatFromHalf(u16_arg(0)) == FloatFromHalf(u16_arg(1));
                break;
            case IR::Opcode::FPOrdEqual32:
                result.bits = f32_arg(0) == f32_arg(1);
                break;
            case IR::Opcode::LogicalAnd:
                result.bits = (bits(0) & bits(1)) != 0;
                break;
            case IR::Opcode::LogicalNot:
                result.bits = bits(0) == 0;
                break;
            case IR::Opcode::BitwiseXor32:
                result.bits = u32_arg(0) ^ u32_arg(1);
                break;
            case IR::Opcode::BitwiseOr32:
                result.bits = u32_arg(0) | u32_arg(1);
                break;
            case IR::Opcode::BitFieldUExtract: {
                const uint32_t offset{u32_arg(1)};
                const uint32_t count{u32_arg(2)};
                if (offset + count > 32) {
                    result.poison = true;
                } else {
                    result.bits = count == 32 ? u32_arg(0)
                                              : (u32_arg(0) >> offset) & ((1U << count) - 1);
                }
                break;
            }
            case IR::Opcode::IEqual:
                result.bits = u32_arg(0) == u32_arg(1);
                break;
            case IR::Opcode::INotEqual:
                result.bits = u32_arg(0) != u32_arg(1);
                break;
            case IR::Opcode::ULessThanEqual:
                result.bits = u32_arg(0) <= u32_arg(1);
                break;
            case IR::Opcode::UGreaterThanEqual:
                result.bits = u32_arg(0) >= u32_arg(1);
                break;
            case IR::Opcode::PackDouble2x32:
            case IR::Opcode::UnpackDouble2x32:
                result.bits = bits(0);
                break;
            case IR::Opcode::FPAbs64:
                result.bits = bits(0) & ~(uint64_t{1} << 63);
                break;
            case IR::Opcode::FPNeg64:
                result.bits = bits(0) ^ (uint64_t{1} << 63);
                break;
            case IR::Opcode::ConvertF32F64:
                result.bits = f32_bits(static_cast<float>(f64_arg(0)));
                break;
            case IR::Opcode::ConvertF64F32:
                result.bits = f64_bits(f32_arg(0));
                break;
            case IR::Opcode::FPAdd32:
                result.bits = f32_bits(f32_arg(0) + f32_arg(1));
                break;
            case IR::Opcode::FPAdd64:
                result.bits = f64_bits(f64_arg(0) + f64_arg(1));
                break;
#define EVAL_FLOAT_WIDTHS(name, expr)                                                              \
    case IR::Opcode::name##16:                                                                     \
        expr(16);                                                                                  \
        break;                                                                                     \
    case IR::Opcode::name##32:                                                                     \
        expr(32);                                                                                  \
        break;                                                                                     \
    case IR::Opcode::name##64:                                                                     \
        expr(64);                                                                                  \
        break;
#define EVAL_ROUND(fn) [&](int w) { result.bits = float_bits(fn(float_arg(0, w)), w); }
                EVAL_FLOAT_WIDTHS(FPTrunc, EVAL_ROUND(std::trunc))
                EVAL_FLOAT_WIDTHS(FPFloor, EVAL_ROUND(std::floor))
                EVAL_FLOAT_WIDTHS(FPCeil, EVAL_ROUND(std::ceil))
                EVAL_FLOAT_WIDTHS(FPRoundEven, EVAL_ROUND(std::nearbyint))
                EVAL_FLOAT_WIDTHS(FPIsNan, [&](int w) { result.bits = std::isnan(float_arg(0, w)); })
                EVAL_FLOAT_WIDTHS(FPOrdGreaterThanEqual, [&](int w) {
                    result.bits = float_arg(0, w) >= float_arg(1, w);
                })
                EVAL_FLOAT_WIDTHS(FPOrdLessThan, [&](int w) {
                    result.bits = float_arg(0, w) < float_arg(1, w);
                })
                // OpFClamp: undefined for NaN, and when the bounds are out of order
                EVAL_FLOAT_WIDTHS(FPClamp, [&](int w) {
                    const double value{float_arg(0, w)};
                    const double min{float_arg(1, w)};
                    const double max{float_arg(2, w)};
                    if (std::isnan(value) || std::isnan(min) || std::isnan(max) || min > max) {
                        result.poison = true;
                    } else {
                        result.bits = float_bits(std::clamp(value, min, max), w);
                    }
                })
#define EVAL_CONVERT(dest, sign, width)                                                            \
    case IR::Opcode::Convert##sign##dest##F16:                                                     \
        convert(16, #sign[0] == 'S', width);                                                       \
        break;                                                                                     \
    case IR::Opcode::Convert##sign##dest##F32:                                                     \
        convert(32, #sign[0] == 'S', width);                                                       \
        break;                                                                                     \
    case IR::Opcode::Convert##sign##dest##F64:                                                     \
        convert(64, #sign[0] == 'S', width);                                                       \
        break;
                EVAL_CONVERT(16, S, 16)
                EVAL_CONVERT(16, U, 16)
                EVAL_CONVERT(32, S, 32)
                EVAL_CONVERT(32, U, 32)
                EVAL_CONVERT(64, S, 64)
                EVAL_CONVERT(64, U, 64)
#undef EVAL_CONVERT
#undef EVAL_ROUND
#undef EVAL_FLOAT_WIDTHS
            default:
                throw std::runtime_error(std::string{"unexpected opcode "} +
                                         std::string{IR::NameOf(step.opcode)});
            }
            values[s] = result;
        }
        return out;
    }

private:
    struct Operand {
        uint64_t imm{};
        std::optional<size_t> inst;
    };
    struct Step {
        IR::Opcode opcode;
        std::vector<Operand> args;
        IR::Reg reg{};
    };

    static uint64_t Immediate(const IR::Value& value) {
        switch (value.Type()) {
        case IR::Type::U1:
            return value.U1() ? 1 : 0;
        case IR::Type::U32:
            return value.U32();
        case IR::Type::U64:
            return value.U64();
        case IR::Type::F32:
            return std::bit_cast<uint32_t>(value.F32());
        case IR::Type::F64:
            return std::bit_cast<uint64_t>(value.F64());
        default:
            throw std::runtime_error("unexpected immediate type");
        }
    }

    static float Saturate(float value) {
        return std::isnan(value) ? 0.0f : std::clamp(value, 0.0f, 1.0f);
    }

    std::vector<Step> steps;
    std::vector<Value> values;
};

inline uint64_t Field(uint64_t word, uint32_t offset, uint32_t width) {
    return (word >> offset) & ((uint64_t{1} << width) - 1);
}

inline uint64_t WithField(uint64_t word, uint32_t offset, uint32_t width, uint64_t value) {
    const uint64_t mask{((uint64_t{1} << width) - 1) << offset};
    return (word & ~mask) | ((value << offset) & mask);
}

// The 20-bit signed immediate of SHR and SHL: bits 20-38 and the sign in bit 56. SHF keeps its
// mode in bits 37-38 and its amount in bits 20-25.
inline uint64_t WithImm20(uint64_t word, int32_t value) {
    return WithField(WithField(word, 20, 19, static_cast<uint32_t>(value) & 0x7ffff), 56, 1,
                     value < 0 ? 1 : 0);
}

inline const std::vector<uint32_t>& Bases() {
    static const std::vector<uint32_t> bases{[] {
        std::vector<uint32_t> values{0,           1,           0x7fffffffU, 0x80000000U, 0xffffffffU,
                                0x55555555U, 0xaaaaaaaaU, 0x87654321U, 0x9abcdef0U};
        uint32_t state{0x5ef};
        for (int i = 0; i < 3; ++i) {
            state = state * 1664525U + 1013904223U;
            values.push_back(state);
        }
        return values;
    }()};
    return bases;
}

// Every amount up to 255, amounts with high bits set, and a few random ones.
inline const std::vector<uint32_t>& ShiftAmounts() {
    static const std::vector<uint32_t> amounts{[] {
        std::vector<uint32_t> values;
        for (uint32_t amount = 0; amount < 256; ++amount) {
            values.push_back(amount);
        }
        for (const uint32_t amount :
             {0x100U, 0x101U, 0x11fU, 0x120U, 0x13fU, 0x140U, 0x7fffffffU, 0x80000000U, 0x80000001U,
              0x8000001fU, 0xffffffe0U, 0xffffffc1U, 0xfffffffeU, 0xffffffffU}) {
            values.push_back(amount);
        }
        uint32_t state{0x5af};
        for (int i = 0; i < 16; ++i) {
            state = state * 1664525U + 1013904223U;
            values.push_back(state);
        }
        return values;
    }()};
    return amounts;
}

// Immediate amounts: 0-127 and the ends of the 20-bit signed range.
inline const std::vector<int32_t>& ImmediateAmounts() {
    static const std::vector<int32_t> amounts{[] {
        std::vector<int32_t> values;
        for (int32_t amount = 0; amount < 128; ++amount) {
            values.push_back(amount);
        }
        for (const int32_t amount : {0x100, 0x13f, 0x7ffff, -1, -2, -32, -33, -64, -0x80000}) {
            values.push_back(amount);
        }
        return values;
    }()};
    return amounts;
}

} // namespace EdgeCases
