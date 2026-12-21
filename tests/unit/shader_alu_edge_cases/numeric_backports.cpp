// SPDX-License-Identifier: GPL-2.0-or-later
// F2I and the float64 lowering for hosts without float64, run under SPIR-V's rules:
// - F2I saturates every float, NaN and the 32-bit and 64-bit limits included, and never hands
//   the conversion or the clamp a value they leave undefined, with and without float64 lowered.
// - F2I reads a double constant buffer operand whole.
// - Lowering a double to a float subtracts the exponent bias difference, and leaves no double
//   type or immediate behind (min/max, selects and the 20-bit immediates of double instructions).
// An optional argument runs only the section of that name.

#include <cstring>
#include <limits>

#include "ir_evaluator.h"

using namespace EdgeCases;

namespace {
enum class Src : u64 { F16 = 1, F32 = 2, F64 = 3 };
enum class Dest : u64 { I16 = 1, I32 = 2, I64 = 3 };

const char* Name(Src src) {
    return src == Src::F16 ? "F16" : src == Src::F32 ? "F32" : "F64";
}
const char* Name(Dest dest) {
    return dest == Dest::I16 ? "16" : dest == Dest::I32 ? "32" : "64";
}

// F2I.<dest>.<src>.TRUNC R0, R2
u64 F2IReg(Src src, Dest dest, bool is_signed) {
    return 0x5CB0000000000000ULL | (u64{2} << 20) | (static_cast<u64>(dest) << 8) |
           (static_cast<u64>(src) << 10) | (u64{is_signed} << 12) | (u64{3} << 39);
}

// The value the lowering hands to float instructions: the mantissa truncated, beyond the largest
// float an infinity, below the smallest normal float a zero.
f64 LoweredDouble(f64 value) {
    if (std::isnan(value) || std::isinf(value)) {
        return value;
    }
    const u64 bits{std::bit_cast<u64>(value)};
    const s32 exp{static_cast<s32>((bits >> 52) & 0x7ff)};
    const bool negative{(bits >> 63) != 0};
    if (exp <= 1023 - 127) {
        return negative ? -0.0 : 0.0;
    }
    if (exp >= 1023 - 127 + 0xff) {
        return negative ? -INFINITY : INFINITY;
    }
    return std::bit_cast<f64>(bits & ~((u64{1} << 29) - 1));
}

void F2ISaturates() {
    const f64 inputs[]{0.0,
                       -0.0,
                       1.75,
                       -1.75,
                       100.5,
                       -100.5,
                       32767.0,
                       32768.0,
                       -32769.0,
                       65535.0,
                       65536.0,
                       65504.0,
                       2147483520.0, // largest float below 2^31
                       2147483647.0,
                       2147483648.0,
                       -2147483648.0,
                       -2147483904.0,
                       4294967040.0, // largest float below 2^32
                       4294967295.0,
                       4294967296.0,
                       0x1.fffffep62,
                       0x1p63,
                       -0x1p63,
                       -0x1.000002p63,
                       0x1.fffffffffffffp62,
                       0x1.fffffep63,
                       0x1p64,
                       1e30,
                       -1e30,
                       INFINITY,
                       -INFINITY,
                       NAN};
    for (const bool lowered : {false, true}) {
        for (const Src src : {Src::F16, Src::F32, Src::F64}) {
            if (lowered && src != Src::F64) {
                continue;
            }
            for (const Dest dest : {Dest::I16, Dest::I32, Dest::I64}) {
                for (const bool is_signed : {false, true}) {
                    const std::string form{std::string{"F2I."} + (is_signed ? "S" : "U") +
                                           Name(dest) + "." + Name(src) +
                                           (lowered ? " lowered" : "")};
                    auto translation{Translate(&TranslatorVisitor::F2I_reg,
                                               F2IReg(src, dest, is_signed), false, form)};
                    if (!translation) {
                        continue;
                    }
                    if (lowered) {
                        Shader::Optimization::LowerFp64ToFp32(translation->program);
                    }
                    Evaluator evaluator{translation->block};
                    const int width{dest == Dest::I16 ? 16 : dest == Dest::I32 ? 32 : 64};
                    for (const f64 input : inputs) {
                        Inputs in;
                        f64 source{input};
                        if (src == Src::F16) {
                            const u16 half{HalfFromFloat(static_cast<f32>(input))};
                            in.regs[2] = half;
                            source = FloatFromHalf(half);
                        } else if (src == Src::F32) {
                            const f32 single{static_cast<f32>(input)};
                            in.regs[2] = std::bit_cast<u32>(single);
                            source = single;
                        } else {
                            const u64 bits{std::bit_cast<u64>(input)};
                            in.regs[2] = static_cast<u32>(bits);
                            in.regs[3] = static_cast<u32>(bits >> 32);
                            if (lowered) {
                                source = LoweredDouble(input);
                            }
                        }
                        u64 expected{};
                        if (std::isnan(source)) {
                            // NaN: the special cases of TranslateF2I, else zero
                            const bool special{(src == Src::F64) != (dest == Dest::I64)};
                            if (special && dest == Dest::I32) {
                                expected = 0x8000'0000U;
                            } else if (special && dest == Dest::I64) {
                                expected = 0x8000'0000'0000'0000ULL;
                            }
                        } else {
                            const f64 value{std::trunc(source)};
                            const f64 min{is_signed ? -std::ldexp(1.0, width - 1) : 0.0};
                            const f64 limit{std::ldexp(1.0, is_signed ? width - 1 : width)};
                            if (value >= limit) {
                                expected = is_signed ? (u64{1} << (width - 1)) - 1
                                                     : (width == 64 ? ~u64{0}
                                                                    : (u64{1} << width) - 1);
                            } else if (value <= min) {
                                expected = is_signed ? static_cast<u64>(static_cast<s64>(min)) : 0;
                            } else {
                                expected = is_signed ? static_cast<u64>(static_cast<s64>(value))
                                                     : static_cast<u64>(value);
                            }
                        }
                        Outputs out;
                        try {
                            out = evaluator.Run(in);
                        } catch (const std::exception& e) {
                            Check(false, form + " threw: " + e.what());
                            break;
                        }
                        u64 result{out.dest.bits};
                        bool poison{out.dest.poison};
                        if (width == 64) {
                            result = static_cast<u32>(result) | (out.dest_hi.bits << 32);
                            poison |= out.dest_hi.poison;
                        } else {
                            // A 16-bit result is written as its 32-bit conversion
                            expected = static_cast<u32>(expected);
                            if (width == 16 && is_signed) {
                                expected = static_cast<u32>(
                                    static_cast<s32>(static_cast<s16>(static_cast<u16>(expected))));
                            }
                            result = static_cast<u32>(result);
                        }
                        char text[160];
                        std::snprintf(text, sizeof(text), " of %a: %s%llx, expected %llx", input,
                                      poison ? "poison " : "",
                                      static_cast<unsigned long long>(result),
                                      static_cast<unsigned long long>(expected));
                        Check(!poison && result == expected, form + text);
                    }
                }
            }
        }
    }
}

// F2I.S64.F64 R0, c[0][0x10]
void F2IDoubleCbuf() {
    const u64 word{0x4CB0000000000000ULL | (u64{0x10 / 4} << 20) | (u64{3} << 8) |
                   (u64{3} << 10) | (u64{1} << 12) | (u64{3} << 39)};
    auto translation{Translate(&TranslatorVisitor::F2I_cbuf, word, false, "F2I.S64.F64 cbuf")};
    if (!translation) {
        return;
    }
    Evaluator evaluator{translation->block};
    for (const f64 value : {0x1p21 + 1, 0x1p52 + 1, -12345678901.0}) {
        const u64 bits{std::bit_cast<u64>(value)};
        Inputs in;
        in.cbuf_words = std::unordered_map<u32, u32>{{0x10, static_cast<u32>(bits)},
                                                     {0x14, static_cast<u32>(bits >> 32)}};
        const Outputs out{evaluator.Run(in)};
        const u64 result{static_cast<u32>(out.dest.bits) | (out.dest_hi.bits << 32)};
        char text[96];
        std::snprintf(text, sizeof(text), "F2I.S64.F64 c[0][0x10] of %a: %lld", value,
                      static_cast<long long>(result));
        Check(static_cast<s64>(result) == static_cast<s64>(value), text);
    }
}

// F2F.F32.F64 R0, R2 with float64 lowered: the double's bits become a float's
void LoweringRebias() {
    const u64 word{0x5CA8000000000000ULL | (u64{2} << 20) | (u64{3} << 10) | (u64{2} << 8)};
    auto translation{Translate(&TranslatorVisitor::F2F_reg, word, false, "F2F.F32.F64")};
    if (!translation) {
        return;
    }
    Shader::Optimization::LowerFp64ToFp32(translation->program);
    Evaluator evaluator{translation->block};
    const f64 inputs[]{1.0,     -1.0,     0.5,     3.0,          1e-30,        -1e30,
                       0x1p127, 0x1p128,  0x1p-126, 0x1p-127,    1.0 / 3.0,    65504.0,
                       0.0,     -0.0,     INFINITY, -INFINITY,   NAN,          0x1.fffffep127};
    for (const f64 input : inputs) {
        const u64 bits{std::bit_cast<u64>(input)};
        Inputs in;
        in.regs[2] = static_cast<u32>(bits);
        in.regs[3] = static_cast<u32>(bits >> 32);
        Outputs out;
        try {
            out = evaluator.Run(in);
        } catch (const std::exception& e) {
            Check(false, std::string{"F2F.F32.F64 lowered threw: "} + e.what());
            return;
        }
        const f32 result{std::bit_cast<f32>(static_cast<u32>(out.dest.bits))};
        const f64 expected{LoweredDouble(input)};
        const bool same{std::isnan(expected) ? std::isnan(result)
                                             : std::bit_cast<u32>(result) ==
                                                   std::bit_cast<u32>(static_cast<f32>(expected))};
        char text[96];
        std::snprintf(text, sizeof(text), "F2F.F32.F64 lowered of %a: %a, expected %a", input,
                      static_cast<f64>(result), expected);
        Check(!out.dest.poison && same, text);
    }
}

// The 20-bit immediate of a double instruction: the top 19 bits of the value after its sign, and
// the sign in bit 56
u64 DoubleImm20(f64 value) {
    const u64 bits{std::bit_cast<u64>(value)};
    return (((bits >> 44) & 0x7ffff) << 20) | ((bits >> 63) << 56);
}

void LoweringLeavesNoDoubles() {
    struct Form {
        const char* name;
        Handler handler;
        u64 word;
    };
    const Form forms[]{
        {"DADD R0, R2, 0.5", &TranslatorVisitor::DADD_imm,
         0x3870000000000000ULL | DoubleImm20(0.5) | (u64{2} << 8)},
        {"DMUL R0, R2, -2.0", &TranslatorVisitor::DMUL_imm,
         0x3880000000000000ULL | DoubleImm20(-2.0) | (u64{2} << 8)},
        {"DFMA R0, R2, 0.5, R4", &TranslatorVisitor::DFMA_imm,
         0x3670000000000000ULL | DoubleImm20(0.5) | (u64{4} << 39) | (u64{2} << 8)},
        {"DMNMX R0, R2, R4, P0", &TranslatorVisitor::DMNMX_reg,
         0x5c50000000000000ULL | (u64{2} << 8) | (u64{4} << 20)},
        {"DMNMX R0, R2, 0.5, PT", &TranslatorVisitor::DMNMX_imm,
         0x3850000000000000ULL | DoubleImm20(0.5) | (u64{7} << 39) | (u64{2} << 8)},
        {"DSETP.LT.AND P0, PT, R2, 0.5, PT", &TranslatorVisitor::DSETP_imm,
         0x3680000000000000ULL | DoubleImm20(0.5) | (u64{1} << 48) | (u64{7} << 39) |
             (u64{2} << 8) | 7},
        {"F2F.F64.F64 R0, R2", &TranslatorVisitor::F2F_reg,
         0x5CA8000000000000ULL | (u64{2} << 20) | (u64{3} << 10) | (u64{3} << 8)},
        {"F2I.S32.F64 R0, R2", &TranslatorVisitor::F2I_reg, F2IReg(Src::F64, Dest::I32, true)},
        {"F2I.U64.F64 R0, R2", &TranslatorVisitor::F2I_reg, F2IReg(Src::F64, Dest::I64, false)},
    };
    for (const Form& form : forms) {
        auto translation{Translate(form.handler, form.word, false, form.name)};
        if (!translation) {
            continue;
        }
        Shader::Optimization::LowerFp64ToFp32(translation->program);
        bool clean{true};
        std::string what;
        for (const IR::Inst& inst : translation->block.Instructions()) {
            if (inst.Type() == IR::Type::F64) {
                clean = false;
                what += std::string{" "} + std::string{IR::NameOf(inst.GetOpcode())};
            }
            for (size_t arg = 0; arg < inst.NumArgs(); ++arg) {
                const IR::Value value{inst.Arg(arg)};
                if (value.IsImmediate() && value.Type() == IR::Type::F64) {
                    clean = false;
                    what += std::string{" imm64 in "} + std::string{IR::NameOf(inst.GetOpcode())};
                }
            }
        }
        Check(clean, std::string{form.name} + " lowered leaves no double:" + what);
    }
}
} // Anonymous namespace

int main(int argc, char** argv) {
    const auto run{[&](const char* name, void (*section)()) {
        if (argc < 2 || std::strcmp(argv[1], name) == 0) {
            try {
                section();
            } catch (const std::exception& e) {
                Check(false, std::string{name} + " threw: " + e.what());
            }
        }
    }};
    run("f2i", F2ISaturates);
    run("cbuf", F2IDoubleCbuf);
    run("rebias", LoweringRebias);
    run("doubles", LoweringLeavesNoDoubles);
    return Finish("numeric backports");
}
