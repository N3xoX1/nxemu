// SPDX-License-Identifier: GPL-2.0-or-later
// Maxwell IMUL and IMAD. The bits are those of Mesa's two compilers for these cards, which agree:
// nak (sm50.rs, OpIMul and OpIMad) and codegen (nv50_ir_emit_gm107.cpp, emitIMUL and emitIMAD).
// IMUL: 39 high half, 40 and 41 signed operands. IMAD: 48 and 53 signed operands, 51 negates the
// product, 52 negates the addend, 54 high half. ptxas (NVIDIA, CUDA 12.4) gives the same bits for the
// signed and high forms, and 50 for mad.hi.sat.s32, the only one that saturates. The forms that nothing confirms must be refused.
#include <functional>

#include "ir_evaluator.h"
#include "yuzu_shader_recompiler/exception.h"

namespace {
using namespace EdgeCases;

constexpr uint32_t A_REG{4};
constexpr uint32_t B_REG{5};
constexpr uint32_t C_REG{6};
constexpr uint64_t CBUF{0x0000000005200000ULL}; // c[0x0][0x148]
constexpr std::array<uint32_t, 12> VALUES{0U,          1U,          2U,          3U,
                                          0xffffU,     0x10000U,    0x12345678U, 0x7fffffffU,
                                          0x80000000U, 0x87654321U, 0xfffffffeU, 0xffffffffU};

enum class Source { Reg, Cbuf, Imm };

uint32_t Product(uint32_t a, uint32_t b, bool high, bool a_signed, bool b_signed) {
    if (!high) {
        return a * b;
    }
    // Both fit in 33 bits. The low 64 bits of the product hold its high half in any case.
    const int64_t wide_a{a_signed ? int64_t{static_cast<int32_t>(a)} : int64_t{a}};
    const int64_t wide_b{b_signed ? int64_t{static_cast<int32_t>(b)} : int64_t{b}};
    return static_cast<uint32_t>((static_cast<uint64_t>(wide_a) * static_cast<uint64_t>(wide_b)) >> 32);
}

void CheckForm(const char* form, Handler handler, uint64_t word, Source b_source, Source c_source,
               bool has_c, const std::function<uint32_t(uint32_t, uint32_t, uint32_t)>& expected) {
    const std::unique_ptr<Translation> t{Translate(handler, word, false, form)};
    if (!t) {
        return;
    }
    Evaluator eval{t->block};
    Inputs in;
    for (const uint32_t a : VALUES) {
        for (const uint32_t b : VALUES) {
            for (const uint32_t c : VALUES) {
                in.regs[A_REG] = a;
                in.regs[B_REG] = b;
                in.regs[C_REG] = c;
                in.cbuf = b_source == Source::Cbuf ? b : c;
                const uint32_t used_b{b_source == Source::Imm ? 0x7fffU : b};
                const Outputs out{eval.Run(in)};
                const uint32_t want{expected(a, used_b, c)};
                const bool ok{out.dest_reg == IR::Reg::R7 && !out.dest.poison &&
                              static_cast<uint32_t>(out.dest.bits) == want};
                if (!Check(ok, form) && failures <= 20) {
                    std::fprintf(stderr, "  word %016llx a %08x b %08x c %08x: expected %08x, got %08x\n",
                                 static_cast<unsigned long long>(word), a, used_b, c, want,
                                 static_cast<uint32_t>(out.dest.bits));
                }
                if (!has_c) {
                    break;
                }
            }
            if (b_source == Source::Imm) {
                break;
            }
        }
    }
}

uint64_t Bits(uint32_t offset, bool set) {
    return set ? uint64_t{1} << offset : 0;
}

void Multiply() {
    struct Form {
        const char* name;
        Handler handler;
        uint64_t word;
        Source b;
    };
    const std::array<Form, 3> forms{{
        {"IMUL register", &TranslatorVisitor::IMUL_reg, 0x5c38000000000000ULL | uint64_t{B_REG} << 20,
         Source::Reg},
        {"IMUL constant buffer", &TranslatorVisitor::IMUL_cbuf, 0x4c38000000000000ULL | CBUF, Source::Cbuf},
        {"IMUL immediate", &TranslatorVisitor::IMUL_imm, 0x3838000000000000ULL | uint64_t{0x7fff} << 20,
         Source::Imm},
    }};
    for (const Form& form : forms) {
        for (uint32_t mode = 0; mode < 8; ++mode) {
            const bool high{(mode & 1) != 0};
            const bool a_signed{(mode & 2) != 0};
            const bool b_signed{(mode & 4) != 0};
            const uint64_t word{form.word | 7 | uint64_t{A_REG} << 8 | Bits(39, high) |
                                Bits(40, a_signed) | Bits(41, b_signed)};
            CheckForm(form.name, form.handler, word, form.b, Source::Reg, false,
                      [&](uint32_t a, uint32_t b, uint32_t) {
                          return Product(a, b, high, a_signed, b_signed);
                      });
        }
    }
}

void MultiplyAdd() {
    struct Form {
        const char* name;
        Handler handler;
        uint64_t word;
        Source b, c;
    };
    const std::array<Form, 4> forms{{
        {"IMAD register", &TranslatorVisitor::IMAD_reg,
         0x5a00000000000000ULL | uint64_t{B_REG} << 20 | uint64_t{C_REG} << 39, Source::Reg, Source::Reg},
        {"IMAD register, constant buffer", &TranslatorVisitor::IMAD_rc,
         0x5200000000000000ULL | CBUF | uint64_t{B_REG} << 39, Source::Reg, Source::Cbuf},
        {"IMAD constant buffer, register", &TranslatorVisitor::IMAD_cr,
         0x4a00000000000000ULL | CBUF | uint64_t{C_REG} << 39, Source::Cbuf, Source::Reg},
        {"IMAD immediate", &TranslatorVisitor::IMAD_imm,
         0x3400000000000000ULL | uint64_t{0x7fff} << 20 | uint64_t{C_REG} << 39, Source::Imm, Source::Reg},
    }};
    for (const Form& form : forms) {
        for (uint32_t mode = 0; mode < 32; ++mode) {
            const bool high{(mode & 1) != 0};
            const bool a_signed{(mode & 2) != 0};
            const bool b_signed{(mode & 4) != 0};
            const bool neg_product{(mode & 8) != 0};
            const bool neg_c{(mode & 16) != 0};
            const uint64_t word{form.word | 7 | uint64_t{A_REG} << 8 | Bits(48, a_signed) |
                                Bits(53, b_signed) | Bits(51, neg_product) | Bits(52, neg_c) |
                                Bits(54, high)};
            if (neg_product && (neg_c || high)) {
                bool refused{};
                try {
                    Translation translation{form.handler, word};
                } catch (const Shader::NotImplementedException&) {
                    refused = true;
                }
                Check(refused, std::string{form.name} + ": an unconfirmed form is refused");
                continue;
            }
            CheckForm(form.name, form.handler, word, form.b, form.c, true,
                      [&](uint32_t a, uint32_t b, uint32_t c) {
                          const uint32_t product{Product(a, b, high, a_signed, b_signed)};
                          return (neg_product ? 0U - product : product) + (neg_c ? 0U - c : c);
                      });
        }
    }
}

// The words are the output of ptxas for sm_50, with other registers in the last one.
void CompiledByPtxas() {
    struct Form {
        const char* name;
        Handler handler;
        uint64_t word;
        std::function<uint32_t(uint32_t, uint32_t, uint32_t)> expected;
    };
    // R0 = R0 op R2, or R0 = R0 op R4 + R2
    const std::array<Form, 6> forms{{
        {"mul.lo.s32", &TranslatorVisitor::IMUL_reg, 0x5c38030000270000ULL,
         [](uint32_t a, uint32_t, uint32_t c) { return a * c; }},
        {"mul.hi.s32", &TranslatorVisitor::IMUL_reg, 0x5c38038000270000ULL,
         [](uint32_t a, uint32_t, uint32_t c) { return Product(a, c, true, true, true); }},
        {"mul.hi.u32", &TranslatorVisitor::IMUL_reg, 0x5c38008000270000ULL,
         [](uint32_t a, uint32_t, uint32_t c) { return Product(a, c, true, false, false); }},
        {"mad.lo.s32", &TranslatorVisitor::IMAD_reg, 0x5a21010000470000ULL,
         [](uint32_t a, uint32_t b, uint32_t c) { return a * b + c; }},
        {"mad.hi.u32", &TranslatorVisitor::IMAD_reg, 0x5a40010000470000ULL,
         [](uint32_t a, uint32_t b, uint32_t c) { return Product(a, b, true, false, false) + c; }},
        {"mad.hi.sat.s32", &TranslatorVisitor::IMAD_reg, 0x5a65010000470000ULL,
         [](uint32_t a, uint32_t b, uint32_t c) {
             const int64_t sum{int64_t{static_cast<int32_t>(Product(a, b, true, true, true))} +
                               static_cast<int32_t>(c)};
             return static_cast<uint32_t>(std::clamp<int64_t>(sum, INT32_MIN, INT32_MAX));
         }},
    }};
    for (const Form& form : forms) {
        const std::unique_ptr<Translation> t{Translate(form.handler, form.word, false, form.name)};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        for (const uint32_t a : VALUES) {
            for (const uint32_t b : VALUES) {
                for (const uint32_t c : VALUES) {
                    in.regs[0] = a;
                    in.regs[4] = b;
                    in.regs[2] = c;
                    const Outputs out{eval.Run(in)};
                    Check(out.dest_reg == IR::Reg::R0 && !out.dest.poison &&
                              static_cast<uint32_t>(out.dest.bits) == form.expected(a, b, c),
                          std::string{form.name} + " as compiled by ptxas");
                }
            }
        }
    }
}
} // Anonymous namespace

int main() {
    CompiledByPtxas();
    Multiply();
    MultiplyAdd();
    return Finish("IMUL and IMAD match the encodings of Mesa");
}
