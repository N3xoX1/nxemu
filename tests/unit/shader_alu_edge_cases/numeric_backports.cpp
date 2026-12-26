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
enum class Src : uint64_t { F16 = 1, F32 = 2, F64 = 3 };
enum class Dest : uint64_t { I16 = 1, I32 = 2, I64 = 3 };

const char* Name(Src src) {
    return src == Src::F16 ? "F16" : src == Src::F32 ? "F32" : "F64";
}
const char* Name(Dest dest) {
    return dest == Dest::I16 ? "16" : dest == Dest::I32 ? "32" : "64";
}

// F2I.<dest>.<src>.TRUNC R0, R2
uint64_t F2IReg(Src src, Dest dest, bool is_signed) {
    return 0x5CB0000000000000ULL | (uint64_t{2} << 20) | (static_cast<uint64_t>(dest) << 8) |
           (static_cast<uint64_t>(src) << 10) | (uint64_t{is_signed} << 12) | (uint64_t{3} << 39);
}

// The value the lowering hands to float instructions: the mantissa truncated, beyond the largest
// float an infinity, below the smallest normal float a zero.
double LoweredDouble(double value) {
    if (std::isnan(value) || std::isinf(value)) {
        return value;
    }
    const uint64_t bits{std::bit_cast<uint64_t>(value)};
    const int32_t exp{static_cast<int32_t>((bits >> 52) & 0x7ff)};
    const bool negative{(bits >> 63) != 0};
    if (exp <= 1023 - 127) {
        return negative ? -0.0 : 0.0;
    }
    if (exp >= 1023 - 127 + 0xff) {
        return negative ? -INFINITY : INFINITY;
    }
    return std::bit_cast<double>(bits & ~((uint64_t{1} << 29) - 1));
}

void F2ISaturates() {
    const double inputs[]{0.0,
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
                    for (const double input : inputs) {
                        Inputs in;
                        double source{input};
                        if (src == Src::F16) {
                            const uint16_t half{HalfFromFloat(static_cast<float>(input))};
                            in.regs[2] = half;
                            source = FloatFromHalf(half);
                        } else if (src == Src::F32) {
                            const float single{static_cast<float>(input)};
                            in.regs[2] = std::bit_cast<uint32_t>(single);
                            source = single;
                        } else {
                            const uint64_t bits{std::bit_cast<uint64_t>(input)};
                            in.regs[2] = static_cast<uint32_t>(bits);
                            in.regs[3] = static_cast<uint32_t>(bits >> 32);
                            if (lowered) {
                                source = LoweredDouble(input);
                            }
                        }
                        uint64_t expected{};
                        if (std::isnan(source)) {
                            // NaN: the special cases of TranslateF2I, else zero
                            const bool special{(src == Src::F64) != (dest == Dest::I64)};
                            if (special && dest == Dest::I32) {
                                expected = 0x8000'0000U;
                            } else if (special && dest == Dest::I64) {
                                expected = 0x8000'0000'0000'0000ULL;
                            }
                        } else {
                            const double value{std::trunc(source)};
                            const double min{is_signed ? -std::ldexp(1.0, width - 1) : 0.0};
                            const double limit{std::ldexp(1.0, is_signed ? width - 1 : width)};
                            if (value >= limit) {
                                expected = is_signed ? (uint64_t{1} << (width - 1)) - 1
                                                     : (width == 64 ? ~uint64_t{0}
                                                                    : (uint64_t{1} << width) - 1);
                            } else if (value <= min) {
                                expected = is_signed ? static_cast<uint64_t>(static_cast<int64_t>(min)) : 0;
                            } else {
                                expected = is_signed ? static_cast<uint64_t>(static_cast<int64_t>(value))
                                                     : static_cast<uint64_t>(value);
                            }
                        }
                        Outputs out;
                        try {
                            out = evaluator.Run(in);
                        } catch (const std::exception& e) {
                            Check(false, form + " threw: " + e.what());
                            break;
                        }
                        uint64_t result{out.dest.bits};
                        bool poison{out.dest.poison};
                        if (width == 64) {
                            result = static_cast<uint32_t>(result) | (out.dest_hi.bits << 32);
                            poison |= out.dest_hi.poison;
                        } else {
                            // A 16-bit result is written as its 32-bit conversion
                            expected = static_cast<uint32_t>(expected);
                            if (width == 16 && is_signed) {
                                expected = static_cast<uint32_t>(
                                    static_cast<int32_t>(static_cast<int16_t>(static_cast<uint16_t>(expected))));
                            }
                            result = static_cast<uint32_t>(result);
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
    const uint64_t word{0x4CB0000000000000ULL | (uint64_t{0x10 / 4} << 20) | (uint64_t{3} << 8) |
                   (uint64_t{3} << 10) | (uint64_t{1} << 12) | (uint64_t{3} << 39)};
    auto translation{Translate(&TranslatorVisitor::F2I_cbuf, word, false, "F2I.S64.F64 cbuf")};
    if (!translation) {
        return;
    }
    Evaluator evaluator{translation->block};
    for (const double value : {0x1p21 + 1, 0x1p52 + 1, -12345678901.0}) {
        const uint64_t bits{std::bit_cast<uint64_t>(value)};
        Inputs in;
        in.cbuf_words = std::unordered_map<uint32_t, uint32_t>{{0x10, static_cast<uint32_t>(bits)},
                                                     {0x14, static_cast<uint32_t>(bits >> 32)}};
        const Outputs out{evaluator.Run(in)};
        const uint64_t result{static_cast<uint32_t>(out.dest.bits) | (out.dest_hi.bits << 32)};
        char text[96];
        std::snprintf(text, sizeof(text), "F2I.S64.F64 c[0][0x10] of %a: %lld", value,
                      static_cast<long long>(result));
        Check(static_cast<int64_t>(result) == static_cast<int64_t>(value), text);
    }
}

// F2F.F32.F64 R0, R2 with float64 lowered: the double's bits become a float's
void LoweringRebias() {
    const uint64_t word{0x5CA8000000000000ULL | (uint64_t{2} << 20) | (uint64_t{3} << 10) | (uint64_t{2} << 8)};
    auto translation{Translate(&TranslatorVisitor::F2F_reg, word, false, "F2F.F32.F64")};
    if (!translation) {
        return;
    }
    Shader::Optimization::LowerFp64ToFp32(translation->program);
    Evaluator evaluator{translation->block};
    const double inputs[]{1.0,     -1.0,     0.5,     3.0,          1e-30,        -1e30,
                       0x1p127, 0x1p128,  0x1p-126, 0x1p-127,    1.0 / 3.0,    65504.0,
                       0.0,     -0.0,     INFINITY, -INFINITY,   NAN,          0x1.fffffep127};
    for (const double input : inputs) {
        const uint64_t bits{std::bit_cast<uint64_t>(input)};
        Inputs in;
        in.regs[2] = static_cast<uint32_t>(bits);
        in.regs[3] = static_cast<uint32_t>(bits >> 32);
        Outputs out;
        try {
            out = evaluator.Run(in);
        } catch (const std::exception& e) {
            Check(false, std::string{"F2F.F32.F64 lowered threw: "} + e.what());
            return;
        }
        const float result{std::bit_cast<float>(static_cast<uint32_t>(out.dest.bits))};
        const double expected{LoweredDouble(input)};
        const bool same{std::isnan(expected) ? std::isnan(result)
                                             : std::bit_cast<uint32_t>(result) ==
                                                   std::bit_cast<uint32_t>(static_cast<float>(expected))};
        char text[96];
        std::snprintf(text, sizeof(text), "F2F.F32.F64 lowered of %a: %a, expected %a", input,
                      static_cast<double>(result), expected);
        Check(!out.dest.poison && same, text);
    }
}

// The 20-bit immediate of a double instruction: the top 19 bits of the value after its sign, and
// the sign in bit 56
uint64_t DoubleImm20(double value) {
    const uint64_t bits{std::bit_cast<uint64_t>(value)};
    return (((bits >> 44) & 0x7ffff) << 20) | ((bits >> 63) << 56);
}

void LoweringLeavesNoDoubles() {
    struct Form {
        const char* name;
        Handler handler;
        uint64_t word;
    };
    const Form forms[]{
        {"DADD R0, R2, 0.5", &TranslatorVisitor::DADD_imm,
         0x3870000000000000ULL | DoubleImm20(0.5) | (uint64_t{2} << 8)},
        {"DMUL R0, R2, -2.0", &TranslatorVisitor::DMUL_imm,
         0x3880000000000000ULL | DoubleImm20(-2.0) | (uint64_t{2} << 8)},
        {"DFMA R0, R2, 0.5, R4", &TranslatorVisitor::DFMA_imm,
         0x3670000000000000ULL | DoubleImm20(0.5) | (uint64_t{4} << 39) | (uint64_t{2} << 8)},
        {"DMNMX R0, R2, R4, P0", &TranslatorVisitor::DMNMX_reg,
         0x5c50000000000000ULL | (uint64_t{2} << 8) | (uint64_t{4} << 20)},
        {"DMNMX R0, R2, 0.5, PT", &TranslatorVisitor::DMNMX_imm,
         0x3850000000000000ULL | DoubleImm20(0.5) | (uint64_t{7} << 39) | (uint64_t{2} << 8)},
        {"DSETP.LT.AND P0, PT, R2, 0.5, PT", &TranslatorVisitor::DSETP_imm,
         0x3680000000000000ULL | DoubleImm20(0.5) | (uint64_t{1} << 48) | (uint64_t{7} << 39) |
             (uint64_t{2} << 8) | 7},
        {"F2F.F64.F64 R0, R2", &TranslatorVisitor::F2F_reg,
         0x5CA8000000000000ULL | (uint64_t{2} << 20) | (uint64_t{3} << 10) | (uint64_t{3} << 8)},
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
