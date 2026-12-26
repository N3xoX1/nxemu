// SPDX-License-Identifier: GPL-2.0-or-later
// Maxwell SHF against PTX. SHF.R gives the low word of hi:lo >> n and SHF.L the high word of
// hi:lo << n. ptxas -arch=sm_50 emits the 32-bit forms for PTX shf.{l,r}.{wrap,clamp}.b32, so
// there n = c & 31 with .W and min(c, 32) without. It emits .U64 and .S64 without .W for PTX
// shl.b64, shr.u64 and shr.s64 by a register, with nothing around them for amounts of 64 or
// more, so those forms clamp n at 64 as PTX does: by 64, .U64 gives zero and .S64 copies of the
// sign bit. No compiler output uses .W on the 64-bit forms; this test takes n = c & 63, the PTX
// meaning of wrap applied to 64 bits, unconfirmed.
//
// The immediate amount is the 6 bits at 20-25, not the 20-bit immediate of other instructions:
// bits 37-38 hold MaxShift. nvdisasm reads the amount from 20-25 alone and ignores bits 26-36
// and 56; ptxas leaves them zero. Without a Maxwell GPU, what the hardware does with those bits
// set is unconfirmed.
#include "ir_evaluator.h"

namespace {
using namespace EdgeCases;

enum class Mode : uint64_t { U32 = 0, U64 = 2, S64 = 3 };

// Words from ptxas -arch=sm_50.
constexpr uint64_t SHF_R_W_R6_R4_R11_R5{0x5cfc028000b70406ULL};
constexpr uint64_t SHF_R_R7_R4_R11_R5{0x5cf8028000b70407ULL};
constexpr uint64_t SHF_L_W_R14_R4_R11_R5{0x5bfc028000b7040eULL};
constexpr uint64_t SHF_L_R15_R4_R11_R5{0x5bf8028000b7040fULL};
constexpr uint64_t SHF_R_U64_R24_R6_R11_R7{0x5cf803c000b70618ULL};
constexpr uint64_t SHF_R_S64_R12_R6_R11_R7{0x5cf803e000b7060cULL};
constexpr uint64_t SHF_L_U64_R17_R6_R11_R7{0x5bf803c000b70611ULL};
// shf.{l,r}.{wrap,clamp}.b32 by a constant.
constexpr uint64_t SHF_L_W_R10_R0_0x7_R19{0x36fc09800077000aULL};
constexpr uint64_t SHF_R_W_R11_R0_0x7_R19{0x38fc09800077000bULL};
constexpr uint64_t SHF_L_R14_R0_0x9_R19{0x36f809800097000eULL};
constexpr uint64_t SHF_R_R15_R0_0x9_R19{0x38f809800097000fULL};
// shl.b64, shr.u64 and shr.s64 by a constant below 32. ptxas emits no SHF for larger constants.
constexpr uint64_t SHF_L_U64_R21_R6_0x5_R7{0x36f803c000570615ULL};
constexpr uint64_t SHF_L_U64_R5_R22_0x5_R23{0x36f80bc000571605ULL};
constexpr uint64_t SHF_R_U64_R8_R22_0x5_R23{0x38f80bc000571608ULL};
constexpr uint64_t SHF_R_S64_R12_R22_0x5_R23{0x38f80be00057160cULL};
constexpr uint64_t SHF_L_U64_R31_R46_0x1_R47{0x36f817c000172e1fULL};
constexpr uint64_t SHF_R_U64_R38_R46_0x1_R47{0x38f817c000172e26ULL};
constexpr uint64_t SHF_R_S64_R30_R46_0x1_R47{0x38f817e000172e1eULL};
constexpr uint64_t SHF_L_U64_R27_R46_0x1f_R47{0x36f817c001f72e1bULL};
constexpr uint64_t SHF_R_U64_R26_R46_0x1f_R47{0x38f817c001f72e1aULL};
constexpr uint64_t SHF_R_S64_R18_R46_0x1f_R47{0x38f817e001f72e12ULL};

constexpr uint32_t SHIFT_REG{11};

uint32_t LowReg(uint64_t word) {
    return static_cast<uint32_t>(Field(word, 8, 8));
}

uint32_t HighReg(uint64_t word) {
    return static_cast<uint32_t>(Field(word, 39, 8));
}

uint64_t Form(uint64_t word, Mode mode, bool wrap) {
    return WithField(WithField(word, 37, 2, static_cast<uint64_t>(mode)), 50, 1, wrap ? 1 : 0);
}

uint32_t Reference(bool right, Mode mode, bool wrap, uint32_t lo, uint32_t hi, uint32_t amount) {
    const uint64_t value{(uint64_t{hi} << 32) | lo};
    if (mode == Mode::U32) {
        const uint32_t n{wrap ? amount & 31 : std::min(amount, 32U)};
        return right ? static_cast<uint32_t>(value >> n) : static_cast<uint32_t>((value << n) >> 32);
    }
    const uint32_t n{wrap ? amount & 63 : std::min(amount, 64U)};
    if (mode == Mode::S64 && right) {
        return static_cast<uint32_t>(static_cast<int64_t>(value) >> std::min(n, 63U));
    }
    if (n == 64) {
        return 0;
    }
    return right ? static_cast<uint32_t>(value >> n) : static_cast<uint32_t>((value << n) >> 32);
}

struct Golden {
    uint32_t amount;
    uint32_t shf_r_wrap, shf_r_clamp, shf_l_wrap, shf_l_clamp;
    uint64_t shr_u64, shr_s64, shl_b64;
};
// Recorded on an RTX 3050 Ti (sm_86) for lo 0x87654321 and hi 0x9abcdef0. The card matched
// Reference on 1M operands, with every amount up to 255 and amounts with high bits set, and the
// 64-bit shifts by every constant up to 63.
constexpr uint32_t GOLDEN_LO{0x87654321U};
constexpr uint32_t GOLDEN_HI{0x9abcdef0U};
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
        Check(ref(true, Mode::U64, false) == static_cast<uint32_t>(g.shr_u64),
              "reference matches the low word of shr.u64");
        Check(ref(true, Mode::S64, false) == static_cast<uint32_t>(g.shr_s64),
              "reference matches the low word of shr.s64");
        Check(ref(false, Mode::U64, false) == static_cast<uint32_t>(g.shl_b64 >> 32),
              "reference matches the high word of shl.b64");
    }
}

uint64_t WithImmediate(uint64_t word, uint32_t amount) {
    return WithField(word, 20, 6, amount);
}

Handler HandlerFor(bool right, bool immediate) {
    if (immediate) {
        return right ? &TranslatorVisitor::SHF_r_imm : &TranslatorVisitor::SHF_l_imm;
    }
    return right ? &TranslatorVisitor::SHF_r_reg : &TranslatorVisitor::SHF_l_reg;
}

void CheckDest(const Outputs& out, uint64_t word, uint32_t expected, const std::string& form, uint32_t lo, uint32_t hi,
               uint32_t amount) {
    const bool ok{out.dest_reg && static_cast<uint64_t>(*out.dest_reg) == (word & 0xff) &&
                  !out.dest.poison && static_cast<uint32_t>(out.dest.bits) == expected};
    if (!Check(ok, form) && failures <= 20) {
        std::fprintf(stderr,
                     "  word %016llx lo %08x hi %08x amount %08x: expected %08x, got %08x%s\n",
                     static_cast<unsigned long long>(word), lo, hi, amount, expected,
                     static_cast<uint32_t>(out.dest.bits),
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

// Every immediate word with the amount in bits 20-25, against Reference for every base pair.
void CheckImmediate(uint64_t word, const Shape& shape, uint32_t amount, bool fold, const std::string& form) {
    const std::unique_ptr<Translation> t{
        Translate(HandlerFor(shape.right, true), word, fold, form)};
    if (!t) {
        return;
    }
    if (fold) {
        Check(!t->HasFoldableMinMax(), form + ": no min or max of immediates");
        Check(!t->Has(IR::Opcode::SelectU32), form + ": the clamp at 64 folds away");
    }
    Evaluator eval{t->block};
    Inputs in;
    for (const uint32_t lo : Bases()) {
        for (const uint32_t hi : Bases()) {
            in.regs[LowReg(word)] = lo;
            in.regs[HighReg(word)] = hi;
            CheckDest(eval.Run(in), word,
                      Reference(shape.right, shape.mode, shape.wrap, lo, hi, amount), form, lo,
                      hi, amount);
        }
    }
}

void RegisterForm() {
    for (const Shape& shape : Shapes()) {
        const uint64_t base_word{shape.right ? SHF_R_U64_R24_R6_R11_R7 : SHF_L_U64_R17_R6_R11_R7};
        const uint64_t word{Form(base_word, shape.mode, shape.wrap)};
        const std::unique_ptr<Translation> t{
            Translate(HandlerFor(shape.right, false), word, false, "register operand")};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        for (const uint32_t lo : Bases()) {
            for (const uint32_t hi : Bases()) {
                for (const uint32_t amount : ShiftAmounts()) {
                    in.regs[LowReg(word)] = lo;
                    in.regs[HighReg(word)] = hi;
                    in.regs[SHIFT_REG] = amount;
                    CheckDest(eval.Run(in), word,
                              Reference(shape.right, shape.mode, shape.wrap, lo, hi, amount),
                              "register operand result", lo, hi, amount);
                }
            }
        }
    }
}

// Immediate operand, as translated and after constant folding, for every amount the field holds.
void ImmediateForm() {
    for (const Shape& shape : Shapes()) {
        const uint64_t base_word{shape.right ? SHF_R_U64_R8_R22_0x5_R23 : SHF_L_U64_R5_R22_0x5_R23};
        for (uint32_t amount = 0; amount < 64; ++amount) {
            const uint64_t word{WithImmediate(Form(base_word, shape.mode, shape.wrap), amount)};
            for (const bool fold : {false, true}) {
                CheckImmediate(word, shape, amount, fold,
                               fold ? "folded immediate result" : "immediate operand result");
            }
        }
    }
}

// Bits 26-36 and 56 set around the immediate amount. nvdisasm ignores them; unconfirmed on a
// Maxwell GPU.
void ImmediateUnusedBits() {
    constexpr uint64_t unused{(((uint64_t{1} << 11) - 1) << 26) | (uint64_t{1} << 56)};
    for (const Shape& shape : Shapes()) {
        const uint64_t base_word{shape.right ? SHF_R_U64_R8_R22_0x5_R23 : SHF_L_U64_R5_R22_0x5_R23};
        for (const uint32_t amount : {0U, 1U, 5U, 31U, 32U, 33U, 63U}) {
            const uint64_t word{WithImmediate(Form(base_word, shape.mode, shape.wrap), amount) | unused};
            CheckImmediate(word, shape, amount, false, "immediate with bits 26-36 and 56 set");
        }
    }
}

// The exact words ptxas emitted, against the PTX instruction each came from.
void CompilerWords() {
    struct Word {
        uint64_t word;
        Shape shape;
        const char* ptx;
        std::optional<uint32_t> immediate;
    };
    const std::array<Word, 21> words{{
        {SHF_R_W_R6_R4_R11_R5, {true, Mode::U32, true}, "shf.r.wrap.b32", {}},
        {SHF_R_R7_R4_R11_R5, {true, Mode::U32, false}, "shf.r.clamp.b32", {}},
        {SHF_L_W_R14_R4_R11_R5, {false, Mode::U32, true}, "shf.l.wrap.b32", {}},
        {SHF_L_R15_R4_R11_R5, {false, Mode::U32, false}, "shf.l.clamp.b32", {}},
        {SHF_R_U64_R24_R6_R11_R7, {true, Mode::U64, false}, "shr.u64", {}},
        {SHF_R_S64_R12_R6_R11_R7, {true, Mode::S64, false}, "shr.s64", {}},
        {SHF_L_U64_R17_R6_R11_R7, {false, Mode::U64, false}, "shl.b64", {}},
        {SHF_L_W_R10_R0_0x7_R19, {false, Mode::U32, true}, "shf.l.wrap.b32 by 7", 7},
        {SHF_R_W_R11_R0_0x7_R19, {true, Mode::U32, true}, "shf.r.wrap.b32 by 7", 7},
        {SHF_L_R14_R0_0x9_R19, {false, Mode::U32, false}, "shf.l.clamp.b32 by 9", 9},
        {SHF_R_R15_R0_0x9_R19, {true, Mode::U32, false}, "shf.r.clamp.b32 by 9", 9},
        {SHF_L_U64_R21_R6_0x5_R7, {false, Mode::U64, false}, "shl.b64 by 5", 5},
        {SHF_L_U64_R5_R22_0x5_R23, {false, Mode::U64, false}, "shl.b64 by 5", 5},
        {SHF_R_U64_R8_R22_0x5_R23, {true, Mode::U64, false}, "shr.u64 by 5", 5},
        {SHF_R_S64_R12_R22_0x5_R23, {true, Mode::S64, false}, "shr.s64 by 5", 5},
        {SHF_L_U64_R31_R46_0x1_R47, {false, Mode::U64, false}, "shl.b64 by 1", 1},
        {SHF_R_U64_R38_R46_0x1_R47, {true, Mode::U64, false}, "shr.u64 by 1", 1},
        {SHF_R_S64_R30_R46_0x1_R47, {true, Mode::S64, false}, "shr.s64 by 1", 1},
        {SHF_L_U64_R27_R46_0x1f_R47, {false, Mode::U64, false}, "shl.b64 by 31", 31},
        {SHF_R_U64_R26_R46_0x1f_R47, {true, Mode::U64, false}, "shr.u64 by 31", 31},
        {SHF_R_S64_R18_R46_0x1f_R47, {true, Mode::S64, false}, "shr.s64 by 31", 31},
    }};
    for (const Word& w : words) {
        if (w.immediate) {
            Check(Field(w.word, 20, 6) == *w.immediate,
                  std::string{w.ptx} + ": the amount is in bits 20-25");
            for (const bool fold : {false, true}) {
                CheckImmediate(w.word, w.shape, *w.immediate, fold, w.ptx);
            }
            continue;
        }
        const std::unique_ptr<Translation> t{
            Translate(HandlerFor(w.shape.right, false), w.word, false, w.ptx)};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        Inputs in;
        for (const uint32_t lo : Bases()) {
            for (const uint32_t amount : ShiftAmounts()) {
                in.regs[LowReg(w.word)] = lo;
                in.regs[HighReg(w.word)] = ~lo;
                in.regs[SHIFT_REG] = amount;
                CheckDest(eval.Run(in), w.word,
                          Reference(w.shape.right, w.shape.mode, w.shape.wrap, lo, ~lo, amount),
                          w.ptx, lo, ~lo, amount);
            }
        }
    }
}

// .HI (bit 48): SHF.R keeps the high word of the shifted hi:lo. Envytools names bits 48-49
// none, hi, x and xhi. SHF.L with .HI is not a valid encoding and stays refused.
uint32_t HighReference(Mode mode, bool wrap, uint32_t lo, uint32_t hi, uint32_t amount) {
    const uint64_t value{(uint64_t{hi} << 32) | lo};
    if (mode == Mode::U32) {
        const uint32_t n{wrap ? amount & 31 : std::min(amount, 32U)};
        return static_cast<uint32_t>((value >> n) >> 32);
    }
    const uint32_t n{wrap ? amount & 63 : std::min(amount, 64U)};
    if (mode == Mode::S64) {
        return static_cast<uint32_t>((static_cast<int64_t>(value) >> std::min(n, 63U)) >> 32);
    }
    return n == 64 ? 0 : static_cast<uint32_t>((value >> n) >> 32);
}

void HighForm() {
    for (const Mode mode : {Mode::U32, Mode::U64, Mode::S64}) {
        for (const bool wrap : {false, true}) {
            const uint64_t reg_word{WithField(Form(SHF_R_U64_R24_R6_R11_R7, mode, wrap), 48, 1, 1)};
            if (const std::unique_ptr<Translation> t{Translate(
                    &TranslatorVisitor::SHF_r_reg, reg_word, false, "SHF.R.HI register")}) {
                Evaluator eval{t->block};
                Inputs in;
                for (const uint32_t lo : Bases()) {
                    for (const uint32_t hi : Bases()) {
                        for (const uint32_t amount : ShiftAmounts()) {
                            in.regs[LowReg(reg_word)] = lo;
                            in.regs[HighReg(reg_word)] = hi;
                            in.regs[SHIFT_REG] = amount;
                            CheckDest(eval.Run(in), reg_word, HighReference(mode, wrap, lo, hi, amount),
                                      "SHF.R.HI register result", lo, hi, amount);
                        }
                    }
                }
            }
            for (uint32_t amount = 0; amount < 64; ++amount) {
                const uint64_t word{WithField(
                    WithImmediate(Form(SHF_R_U64_R8_R22_0x5_R23, mode, wrap), amount), 48, 1, 1)};
                for (const bool fold : {false, true}) {
                    const std::unique_ptr<Translation> t{
                        Translate(&TranslatorVisitor::SHF_r_imm, word, fold, "SHF.R.HI immediate")};
                    if (!t) {
                        continue;
                    }
                    Evaluator eval{t->block};
                    Inputs in;
                    for (const uint32_t lo : Bases()) {
                        for (const uint32_t hi : Bases()) {
                            in.regs[LowReg(word)] = lo;
                            in.regs[HighReg(word)] = hi;
                            CheckDest(eval.Run(in), word, HighReference(mode, wrap, lo, hi, amount),
                                      "SHF.R.HI immediate result", lo, hi, amount);
                        }
                    }
                }
            }
        }
    }
    // .X (bit 49) and SHF.L with .HI are still refused
    for (const uint64_t bits : {uint64_t{1} << 49, uint64_t{1} << 48}) {
        const bool left{bits == (uint64_t{1} << 48)};
        const uint64_t word{(left ? SHF_L_U64_R17_R6_R11_R7 : SHF_R_U64_R24_R6_R11_R7) | bits};
        bool threw{false};
        try {
            Translation t{left ? &TranslatorVisitor::SHF_l_reg : &TranslatorVisitor::SHF_r_reg, word};
        } catch (const std::exception&) {
            threw = true;
        }
        Check(threw, left ? "SHF.L.HI is refused" : "SHF.R.X is refused");
    }
}
} // Anonymous namespace

int main() {
    try {
        GoldenRows();
        CompilerWords();
        RegisterForm();
        ImmediateForm();
        ImmediateUnusedBits();
        HighForm();
    } catch (const std::exception& e) {
        Check(false, e.what());
    }
    return Finish("SHF matches PTX shf and 64-bit shifts, with .W wrapping 64-bit amounts at 64 and .HI keeping the high word");
}
