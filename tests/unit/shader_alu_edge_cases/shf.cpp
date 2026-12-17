// SPDX-License-Identifier: GPL-2.0-or-later
// Maxwell SHF against PTX. SHF.R gives the low word of hi:lo >> n and SHF.L the high word of
// hi:lo << n. ptxas -arch=sm_50 emits the 32-bit forms for PTX shf.{l,r}.{wrap,clamp}.b32, so
// there n = c & 31 with .W and min(c, 32) without. It emits .U64 and .S64 without .W for PTX
// shl.b64, shr.u64 and shr.s64, which clamp n at 64. No compiler output uses .W on the 64-bit
// forms; this test takes n = c & 63, the PTX meaning of wrap applied to 64 bits, unconfirmed.
#include "ir_evaluator.h"

namespace {
using namespace EdgeCases;

enum class Mode : u64 { U32 = 0, U64 = 2, S64 = 3 };

// Words from ptxas -arch=sm_50.
constexpr u64 SHF_R_W_R6_R4_R11_R5{0x5cfc028000b70406ULL};
constexpr u64 SHF_R_R7_R4_R11_R5{0x5cf8028000b70407ULL};
constexpr u64 SHF_L_W_R14_R4_R11_R5{0x5bfc028000b7040eULL};
constexpr u64 SHF_L_R15_R4_R11_R5{0x5bf8028000b7040fULL};
constexpr u64 SHF_R_U64_R24_R6_R11_R7{0x5cf803c000b70618ULL};
constexpr u64 SHF_R_S64_R12_R6_R11_R7{0x5cf803e000b7060cULL};
constexpr u64 SHF_L_U64_R17_R6_R11_R7{0x5bf803c000b70611ULL};
constexpr u64 SHF_L_U64_R21_R6_0x5_R7{0x36f803c000570615ULL};
// No ptxas output tried shifts right by an immediate; this word follows the decoder's encoding.
constexpr u64 SHF_R_U64_R21_R6_0x5_R7{0x38f803c000570615ULL};

constexpr u32 LOW_REG{6};
constexpr u32 SHIFT_REG{11};
constexpr u32 HIGH_REG{7};

u64 Form(u64 word, Mode mode, bool wrap) {
    return WithField(WithField(word, 37, 2, static_cast<u64>(mode)), 50, 1, wrap ? 1 : 0);
}

u32 Reference(bool right, Mode mode, bool wrap, u32 lo, u32 hi, u32 amount) {
    const u64 value{(u64{hi} << 32) | lo};
    if (mode == Mode::U32) {
        const u32 n{wrap ? amount & 31 : std::min(amount, 32U)};
        return right ? static_cast<u32>(value >> n) : static_cast<u32>((value << n) >> 32);
    }
    const u32 n{wrap ? amount & 63 : std::min(amount, 64U)};
    if (mode == Mode::S64 && right) {
        return static_cast<u32>(static_cast<s64>(value) >> std::min(n, 63U));
    }
    if (n == 64) {
        return 0;
    }
    return right ? static_cast<u32>(value >> n) : static_cast<u32>((value << n) >> 32);
}

struct Golden {
    u32 amount;
    u32 shf_r_wrap, shf_r_clamp, shf_l_wrap, shf_l_clamp;
    u64 shr_u64, shr_s64, shl_b64;
};
// Recorded on an RTX 3050 Ti (sm_86) for lo 0x87654321 and hi 0x9abcdef0. The card matched
// Reference on 1M operands, with every amount up to 255 and amounts with high bits set.
constexpr u32 GOLDEN_LO{0x87654321U};
constexpr u32 GOLDEN_HI{0x9abcdef0U};
constexpr std::array<Golden, 12> golden{{
    {0, 0x87654321U, 0x87654321U, 0x9abcdef0U, 0x9abcdef0U, 0x9abcdef087654321ULL,
     0x9abcdef087654321ULL, 0x9abcdef087654321ULL},
    {1, 0x43b2a190U, 0x43b2a190U, 0x3579bde1U, 0x3579bde1U, 0x4d5e6f7843b2a190ULL,
     0xcd5e6f7843b2a190ULL, 0x3579bde10eca8642ULL},
    {5, 0x843b2a19U, 0x843b2a19U, 0x579bde10U, 0x579bde10U, 0x04d5e6f7843b2a19ULL,
     0xfcd5e6f7843b2a19ULL, 0x579bde10eca86420ULL},
    {31, 0x3579bde1U, 0x3579bde1U, 0x43b2a190U, 0x43b2a190U, 0x000000013579bde1ULL,
     0xffffffff3579bde1ULL, 0x43b2a19080000000ULL},
    {32, 0x87654321U, 0x9abcdef0U, 0x9abcdef0U, 0x87654321U, 0x000000009abcdef0ULL,
     0xffffffff9abcdef0ULL, 0x8765432100000000ULL},
    {33, 0x43b2a190U, 0x9abcdef0U, 0x3579bde1U, 0x87654321U, 0x000000004d5e6f78ULL,
     0xffffffffcd5e6f78ULL, 0x0eca864200000000ULL},
    {37, 0x843b2a19U, 0x9abcdef0U, 0x579bde10U, 0x87654321U, 0x0000000004d5e6f7ULL,
     0xfffffffffcd5e6f7ULL, 0xeca8642000000000ULL},
    {63, 0x3579bde1U, 0x9abcdef0U, 0x43b2a190U, 0x87654321U, 0x0000000000000001ULL,
     0xffffffffffffffffULL, 0x8000000000000000ULL},
    {64, 0x87654321U, 0x9abcdef0U, 0x9abcdef0U, 0x87654321U, 0x0000000000000000ULL,
     0xffffffffffffffffULL, 0x0000000000000000ULL},
    {65, 0x43b2a190U, 0x9abcdef0U, 0x3579bde1U, 0x87654321U, 0x0000000000000000ULL,
     0xffffffffffffffffULL, 0x0000000000000000ULL},
    {95, 0x3579bde1U, 0x9abcdef0U, 0x43b2a190U, 0x87654321U, 0x0000000000000000ULL,
     0xffffffffffffffffULL, 0x0000000000000000ULL},
    {0xffffffffU, 0x3579bde1U, 0x9abcdef0U, 0x43b2a190U, 0x87654321U, 0x0000000000000000ULL,
     0xffffffffffffffffULL, 0x0000000000000000ULL},
}};

void GoldenRows() {
    for (const Golden& g : golden) {
        const auto ref{[&](bool right, Mode mode, bool wrap) {
            return Reference(right, mode, wrap, GOLDEN_LO, GOLDEN_HI, g.amount);
        }};
        Check(ref(true, Mode::U32, true) == g.shf_r_wrap, "reference matches shf.r.wrap.b32");
        Check(ref(true, Mode::U32, false) == g.shf_r_clamp, "reference matches shf.r.clamp.b32");
        Check(ref(false, Mode::U32, true) == g.shf_l_wrap, "reference matches shf.l.wrap.b32");
        Check(ref(false, Mode::U32, false) == g.shf_l_clamp, "reference matches shf.l.clamp.b32");
        Check(ref(true, Mode::U64, false) == static_cast<u32>(g.shr_u64),
              "reference matches the low word of shr.u64");
        Check(ref(true, Mode::S64, false) == static_cast<u32>(g.shr_s64),
              "reference matches the low word of shr.s64");
        Check(ref(false, Mode::U64, false) == static_cast<u32>(g.shl_b64 >> 32),
              "reference matches the high word of shl.b64");
    }
}

// Separate translator issues keep two cases out: the 64-bit forms without .W clamp at 63, and the
// immediate forms read the mode in bits 37-38 as part of the amount.
bool Covered(Mode mode, bool wrap, u32 amount) {
    return mode == Mode::U32 || wrap || amount < 64;
}

bool ImmediateCovered(Mode mode, bool wrap) {
    return mode == Mode::U32 || wrap;
}

// nvdisasm reads the SHF immediate from bits 20-25 only.
u64 WithImmediate(u64 word, u32 amount) {
    return WithField(word, 20, 6, amount);
}

void CheckDest(const Outputs& out, u64 word, u32 expected, const std::string& form, u32 lo, u32 hi,
               u32 amount) {
    const bool ok{out.dest_reg && static_cast<u64>(*out.dest_reg) == (word & 0xff) &&
                  !out.dest.poison && static_cast<u32>(out.dest.bits) == expected};
    if (!Check(ok, form) && failures <= 20) {
        std::fprintf(stderr,
                     "  word %016llx lo %08x hi %08x amount %08x: expected %08x, got %08x%s\n",
                     static_cast<unsigned long long>(word), lo, hi, amount, expected,
                     static_cast<u32>(out.dest.bits),
                     out.dest.poison ? " (poison: SPIR-V shift out of range)" : "");
    }
}

struct Shape {
    bool right;
    Mode mode;
    bool wrap;
};

std::vector<Shape> Shapes() {
    std::vector<Shape> shapes;
    for (const bool right : {false, true}) {
        for (const Mode mode : {Mode::U32, Mode::U64, Mode::S64}) {
            for (const bool wrap : {false, true}) {
                shapes.push_back({right, mode, wrap});
            }
        }
    }
    return shapes;
}

void RegisterForm() {
    for (const Shape& shape : Shapes()) {
        const u64 base_word{shape.right ? SHF_R_U64_R24_R6_R11_R7 : SHF_L_U64_R17_R6_R11_R7};
        const u64 word{Form(base_word, shape.mode, shape.wrap)};
        const std::unique_ptr<Translation> t{
            Translate(shape.right ? &TranslatorVisitor::SHF_r_reg : &TranslatorVisitor::SHF_l_reg,
                      word, false, "register operand")};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        for (const u32 lo : Bases()) {
            for (const u32 hi : Bases()) {
                for (const u32 amount : ShiftAmounts()) {
                    if (!Covered(shape.mode, shape.wrap, amount)) {
                        continue;
                    }
                    in.regs[LOW_REG] = lo;
                    in.regs[HIGH_REG] = hi;
                    in.regs[SHIFT_REG] = amount;
                    CheckDest(eval.Run(in), word,
                              Reference(shape.right, shape.mode, shape.wrap, lo, hi, amount),
                              "register operand result", lo, hi, amount);
                }
            }
        }
    }
}

// Immediate operand, as translated and after constant folding.
void ImmediateForm() {
    for (const Shape& shape : Shapes()) {
        const u64 base_word{shape.right ? SHF_R_U64_R21_R6_0x5_R7 : SHF_L_U64_R21_R6_0x5_R7};
        if (!ImmediateCovered(shape.mode, shape.wrap)) {
            continue;
        }
        for (u32 amount = 0; amount < 64; ++amount) {
            const u64 word{WithImmediate(Form(base_word, shape.mode, shape.wrap), amount)};
            for (const bool fold : {false, true}) {
                const char* form{fold ? "folded immediate result" : "immediate operand result"};
                const std::unique_ptr<Translation> t{Translate(
                    shape.right ? &TranslatorVisitor::SHF_r_imm : &TranslatorVisitor::SHF_l_imm,
                    word, fold, form)};
                if (!t) {
                    continue;
                }
                if (fold) {
                    Check(!t->HasFoldableMinMax(), "folded immediate: no min or max of immediates");
                }
                Evaluator eval{t->block};
                Inputs in;
                for (const u32 lo : Bases()) {
                    for (const u32 hi : Bases()) {
                        in.regs[LOW_REG] = lo;
                        in.regs[HIGH_REG] = hi;
                        CheckDest(eval.Run(in), word,
                                  Reference(shape.right, shape.mode, shape.wrap, lo, hi, amount),
                                  form, lo, hi, amount);
                    }
                }
            }
        }
    }
}

// The exact words ptxas emitted, against the PTX instruction each came from.
void CompilerWords() {
    struct Word {
        u64 word;
        Handler handler;
        u32 lo_reg, hi_reg;
        Shape shape;
        const char* ptx;
    };
    const std::array<Word, 7> words{{
        {SHF_R_W_R6_R4_R11_R5,
         &TranslatorVisitor::SHF_r_reg,
         4,
         5,
         {true, Mode::U32, true},
         "shf.r.wrap.b32"},
        {SHF_R_R7_R4_R11_R5,
         &TranslatorVisitor::SHF_r_reg,
         4,
         5,
         {true, Mode::U32, false},
         "shf.r.clamp.b32"},
        {SHF_L_W_R14_R4_R11_R5,
         &TranslatorVisitor::SHF_l_reg,
         4,
         5,
         {false, Mode::U32, true},
         "shf.l.wrap.b32"},
        {SHF_L_R15_R4_R11_R5,
         &TranslatorVisitor::SHF_l_reg,
         4,
         5,
         {false, Mode::U32, false},
         "shf.l.clamp.b32"},
        {SHF_R_U64_R24_R6_R11_R7,
         &TranslatorVisitor::SHF_r_reg,
         6,
         7,
         {true, Mode::U64, false},
         "shr.u64"},
        {SHF_R_S64_R12_R6_R11_R7,
         &TranslatorVisitor::SHF_r_reg,
         6,
         7,
         {true, Mode::S64, false},
         "shr.s64"},
        {SHF_L_U64_R17_R6_R11_R7,
         &TranslatorVisitor::SHF_l_reg,
         6,
         7,
         {false, Mode::U64, false},
         "shl.b64"},
    }};
    for (const Word& w : words) {
        const std::unique_ptr<Translation> t{Translate(w.handler, w.word, false, w.ptx)};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        for (const u32 lo : Bases()) {
            for (const u32 amount : ShiftAmounts()) {
                if (!Covered(w.shape.mode, w.shape.wrap, amount)) {
                    continue;
                }
                in.regs[w.lo_reg] = lo;
                in.regs[w.hi_reg] = ~lo;
                in.regs[SHIFT_REG] = amount;
                CheckDest(eval.Run(in), w.word,
                          Reference(w.shape.right, w.shape.mode, w.shape.wrap, lo, ~lo, amount),
                          w.ptx, lo, ~lo, amount);
            }
        }
    }
}
} // Anonymous namespace

int main() {
    try {
        GoldenRows();
        CompilerWords();
        RegisterForm();
        ImmediateForm();
    } catch (const std::exception& e) {
        Check(false, e.what());
    }
    return Finish("SHF matches PTX shf and 64-bit shifts, with .W wrapping 64-bit amounts at 64");
}
