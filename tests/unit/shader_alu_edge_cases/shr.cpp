// SPDX-License-Identifier: GPL-2.0-or-later
// Maxwell SHR against PTX shr. ptxas -arch=sm_50 compiles PTX shr.u32 and shr.s32 to one SHR
// without .W, so SHR clamps the amount at 32 as PTX does: amounts of 32 or more give zero, or
// copies of the sign bit when signed. The amount is the whole 32-bit operand. No compiler output
// uses .W or .BREV on SHR; this test keeps the translator's model for them, unconfirmed: .W
// takes the amount modulo 32 and .BREV reverses the source first.
#include "ir_evaluator.h"

namespace {
using namespace EdgeCases;

// Words from ptxas -arch=sm_50.
constexpr uint64_t SHR_U32_R10_R4_R11{0x5c28000000b7040aULL};
constexpr uint64_t SHR_R11_R4_R11{0x5c29000000b7040bULL};
constexpr uint64_t SHR_U32_R24_R7_0x5{0x3828000000570718ULL};
constexpr uint64_t SHR_R17_R7_0x1f{0x3829000001f70711ULL};
constexpr uint64_t SHR_U32_R4_R0_CBUF{0x4c28000005270004ULL}; // SHR.U32 R4, R0, c[0x0][0x148]
constexpr uint64_t SHR_R5_R0_CBUF{0x4c29000005270005ULL};     // SHR R5, R0, c[0x0][0x148]
constexpr uint64_t WRAP{1ULL << 39};
constexpr uint64_t BREV{1ULL << 40};
constexpr uint64_t SIGNED{1ULL << 48};

uint32_t Reverse(uint32_t value) {
    uint32_t result{};
    for (uint32_t bit = 0; bit < 32; ++bit) {
        result |= ((value >> bit) & 1) << (31 - bit);
    }
    return result;
}

uint32_t Reference(uint32_t a, uint32_t amount, bool is_signed, bool wrap, bool brev) {
    const uint32_t base{brev ? Reverse(a) : a};
    const uint32_t n{wrap ? amount & 31 : std::min(amount, 32U)};
    if (is_signed) {
        return static_cast<uint32_t>(static_cast<int32_t>(base) >> std::min(n, 31U));
    }
    return n == 32 ? 0 : base >> n;
}

struct Golden {
    uint32_t a, amount, u, s;
};
// PTX shr.u32/shr.s32 recorded on an RTX 3050 Ti (sm_86). The card matched Reference on 1M
// operands, with every amount up to 255 and amounts with high bits set.
constexpr std::array<Golden, 8> golden{{
    {0x87654321U, 4, 0x08765432U, 0xf8765432U},
    {0x87654321U, 31, 0x00000001U, 0xffffffffU},
    {0x87654321U, 32, 0x00000000U, 0xffffffffU},
    {0x87654321U, 33, 0x00000000U, 0xffffffffU},
    {0x87654321U, 255, 0x00000000U, 0xffffffffU},
    {0x12345678U, 0x100, 0x00000000U, 0x00000000U},
    {0x80000000U, 0x80000000U, 0x00000000U, 0xffffffffU},
    {0xffffffffU, 0xffffffffU, 0x00000000U, 0xffffffffU},
}};

struct Shape {
    bool is_signed, wrap, brev;

    uint64_t Apply(uint64_t word) const {
        return (word & ~(SIGNED | WRAP | BREV)) | (is_signed ? SIGNED : 0) | (wrap ? WRAP : 0) |
               (brev ? BREV : 0);
    }
};

std::vector<Shape> Shapes() {
    std::vector<Shape> shapes;
    for (const bool is_signed : {false, true}) {
        for (const bool wrap : {false, true}) {
            for (const bool brev : {false, true}) {
                shapes.push_back({is_signed, wrap, brev});
            }
        }
    }
    return shapes;
}

void CheckDest(const Outputs& out, uint64_t word, uint32_t expected, const std::string& form, uint32_t a,
               uint32_t amount) {
    const bool ok{out.dest_reg && static_cast<uint64_t>(*out.dest_reg) == (word & 0xff) &&
                  !out.dest.poison && static_cast<uint32_t>(out.dest.bits) == expected};
    if (!Check(ok, form) && failures <= 20) {
        std::fprintf(stderr, "  word %016llx a %08x amount %08x: expected %08x, got %08x%s\n",
                     static_cast<unsigned long long>(word), a, amount, expected,
                     static_cast<uint32_t>(out.dest.bits),
                     out.dest.poison ? " (poison: SPIR-V shift out of range)" : "");
    }
}

void RegisterForm() {
    for (const Shape& shape : Shapes()) {
        const uint64_t word{shape.Apply(SHR_U32_R10_R4_R11)};
        const std::unique_ptr<Translation> t{
            Translate(&TranslatorVisitor::SHR_reg, word, false, "register operand")};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        for (const uint32_t a : Bases()) {
            for (const uint32_t amount : ShiftAmounts()) {
                in.regs[4] = a;
                in.regs[11] = amount;
                CheckDest(eval.Run(in), word,
                          Reference(a, amount, shape.is_signed, shape.wrap, shape.brev),
                          "register operand result", a, amount);
            }
        }
    }
}

// Immediate operand, as translated and after constant folding.
void ImmediateForm() {
    for (const Shape& shape : Shapes()) {
        for (const int32_t imm : ImmediateAmounts()) {
            const uint32_t amount{static_cast<uint32_t>(imm)};
            const uint64_t word{WithImm20(shape.Apply(SHR_U32_R24_R7_0x5), imm)};
            for (const bool fold : {false, true}) {
                const char* form{fold ? "folded immediate result" : "immediate operand result"};
                const std::unique_ptr<Translation> t{
                    Translate(&TranslatorVisitor::SHR_imm, word, fold, form)};
                if (!t) {
                    continue;
                }
                if (fold) {
                    Check(!t->HasFoldableMinMax(), "folded immediate: no min or max of immediates");
                }
                Evaluator eval{t->block};
                Inputs in;
                for (const uint32_t a : Bases()) {
                    in.regs[7] = a;
                    CheckDest(eval.Run(in), word,
                              Reference(a, amount, shape.is_signed, shape.wrap, shape.brev), form,
                              a, amount);
                }
            }
        }
    }
}

void ConstantBufferForm() {
    for (const Shape& shape : Shapes()) {
        const uint64_t word{shape.Apply(SHR_U32_R4_R0_CBUF)};
        const std::unique_ptr<Translation> t{
            Translate(&TranslatorVisitor::SHR_cbuf, word, false, "constant buffer")};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        for (const uint32_t a : Bases()) {
            for (const uint32_t amount : ShiftAmounts()) {
                in.regs[0] = a;
                in.cbuf = amount;
                CheckDest(eval.Run(in), word,
                          Reference(a, amount, shape.is_signed, shape.wrap, shape.brev),
                          "constant buffer operand result", a, amount);
            }
        }
    }
}

// The exact words ptxas emitted, against the PTX shr each came from.
void CompilerWords() {
    struct Word {
        uint64_t word;
        Handler handler;
        uint32_t a_reg;
        std::optional<uint32_t> amount_reg;
        bool is_signed;
    };
    const std::array<Word, 6> words{{
        {SHR_U32_R10_R4_R11, &TranslatorVisitor::SHR_reg, 4, 11, false},
        {SHR_R11_R4_R11, &TranslatorVisitor::SHR_reg, 4, 11, true},
        {SHR_U32_R24_R7_0x5, &TranslatorVisitor::SHR_imm, 7, std::nullopt, false},
        {SHR_R17_R7_0x1f, &TranslatorVisitor::SHR_imm, 7, std::nullopt, true},
        {SHR_U32_R4_R0_CBUF, &TranslatorVisitor::SHR_cbuf, 0, std::nullopt, false},
        {SHR_R5_R0_CBUF, &TranslatorVisitor::SHR_cbuf, 0, std::nullopt, true},
    }};
    for (const Word& w : words) {
        const char* ptx{w.is_signed ? "shr.s32" : "shr.u32"};
        const std::unique_ptr<Translation> t{Translate(w.handler, w.word, false, ptx)};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        const bool immediate{w.handler == &TranslatorVisitor::SHR_imm};
        for (const uint32_t a : Bases()) {
            for (const uint32_t amount : ShiftAmounts()) {
                const uint32_t used{immediate ? static_cast<uint32_t>((w.word >> 20) & 0x7ffff) : amount};
                in.regs[w.a_reg] = a;
                if (w.amount_reg) {
                    in.regs[*w.amount_reg] = amount;
                }
                in.cbuf = amount;
                CheckDest(eval.Run(in), w.word, Reference(a, used, w.is_signed, false, false), ptx,
                          a, used);
            }
        }
    }
}
} // Anonymous namespace

int main() {
    try {
        for (const Golden& g : golden) {
            Check(Reference(g.a, g.amount, false, false, false) == g.u,
                  "reference matches shr.u32");
            Check(Reference(g.a, g.amount, true, false, false) == g.s, "reference matches shr.s32");
        }
        CompilerWords();
        RegisterForm();
        ImmediateForm();
        ConstantBufferForm();
    } catch (const std::exception& e) {
        Check(false, e.what());
    }
    return Finish("SHR matches PTX shr for every amount, including amounts of 32 or more");
}
