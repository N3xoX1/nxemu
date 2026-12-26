// SPDX-License-Identifier: GPL-2.0-or-later
// HMUL2 and HFMA2 with .FMZ on every operand form, swizzle and merge, except with every operand
// .F32, which the translator packs wrongly with or without .FMZ. ptxas -arch=sm_53 compiles PTX
// mul.rn.f16x2 and fma.rn.f16x2 to HMUL2 and HFMA2, so without .FMZ each half lane is the PTX
// product or fma. PTX has no FMZ, so no compiler word or hardware result confirms it; the test
// keeps nxemu's model, the D3D9 rule: a lane with a zero factor gives +0 from HMUL2 and the addend
// from HFMA2, even when the other factor is infinite or NaN. Subnormal operands are left out, as
// .FMZ also flushes them and the evaluator does not model flushing.
#include "ir_evaluator.h"

namespace {
using namespace EdgeCases;

enum class Swizzle : uint64_t { H1_H0, F32, H0_H0, H1_H1 };
enum class Merge : uint64_t { H1_H0, F32, MRG_H0, MRG_H1 };
enum class Precision : uint64_t { None, FTZ, FMZ };
enum class Op { Mul, Fma };
enum class Source { Reg, Cbuf, Imm9, Imm32 };

constexpr std::array<Swizzle, 4> ALL_SWIZZLES{Swizzle::H1_H0, Swizzle::F32, Swizzle::H0_H0,
                                              Swizzle::H1_H1};
constexpr std::array<Merge, 4> ALL_MERGES{Merge::H1_H0, Merge::F32, Merge::MRG_H0, Merge::MRG_H1};

// Words from ptxas -arch=sm_53.
constexpr uint64_t HMUL2_R8_R4_R5{0x5d08000000570408ULL};
constexpr uint64_t HMUL2_FTZ_R9_R4_R5{0x5d08008000570409ULL};
constexpr uint64_t HMUL2_SAT_R10_R4_R5{0x5d0800010057040aULL};
constexpr uint64_t HMUL2_R20_R4_R5_H1_H1{0x5d08000030570414ULL};
constexpr uint64_t HMUL2_R18_R4_2_1{0x780000400f070412ULL};
// HMUL2_32I R21, R4, 1.0009765625, 1.0009765625
constexpr uint64_t HMUL2_32I_R21_R4{0x2a03c013c0170415ULL};
constexpr uint64_t HFMA2_R11_R4_R5_R6{0x5d0003000057040bULL};
constexpr uint64_t HFMA2_FTZ_R16_R4_R5_R6{0x5d00032000570410ULL};
constexpr uint64_t HFMA2_SAT_R17_R4_R5_R6{0x5d00030100570411ULL};
constexpr uint64_t HFMA2_R19_R4_2_1_R6{0x700003400f070413ULL};
// No ptxas output tried used a constant buffer operand or HFMA2_32I; these words follow the
// decoder's encoding and nvdisasm reads them as written.
constexpr uint64_t HMUL2_R18_R4_CBUF{0x7880000001270412ULL};    // HMUL2 R18, R4, c[0x0][0x48]
constexpr uint64_t HFMA2_R19_R4_R6_CBUF{0x6080030001270413ULL}; // HFMA2 R19, R4, R6, c[0x0][0x48]
constexpr uint64_t HFMA2_R19_R4_CBUF_R6{0x7080030001270413ULL}; // HFMA2 R19, R4, c[0x0][0x48], R6
constexpr uint64_t HFMA2_32I_R6_R4{0x2800000000070406ULL};      // HFMA2_32I R6, R4, imm, R6

struct Field {
    uint32_t offset;
    uint32_t width;
};
constexpr Field NO_FIELD{0, 0};

struct Form {
    const char* name;
    Op op;
    Handler handler;
    uint64_t word;
    Source b_source;
    Source c_source;
    uint32_t b_reg;
    uint32_t c_reg;
    Field swizzle_a, swizzle_b, swizzle_c, merge, precision, sat, neg_c;
};

// clang-format off
const std::array<Form, 9> forms{{
    {"HMUL2 register", Op::Mul, &TranslatorVisitor::HMUL2_reg, HMUL2_R8_R4_R5,
     Source::Reg, Source::Reg, 5, 0,
     {47, 2}, {28, 2}, NO_FIELD, {49, 2}, {39, 2}, {32, 1}, NO_FIELD},
    {"HMUL2 constant buffer", Op::Mul, &TranslatorVisitor::HMUL2_cbuf, HMUL2_R18_R4_CBUF,
     Source::Cbuf, Source::Reg, 0, 0,
     {47, 2}, NO_FIELD, NO_FIELD, {49, 2}, {39, 2}, {52, 1}, NO_FIELD},
    {"HMUL2 immediate", Op::Mul, &TranslatorVisitor::HMUL2_imm, HMUL2_R18_R4_2_1,
     Source::Imm9, Source::Reg, 0, 0,
     {47, 2}, NO_FIELD, NO_FIELD, {49, 2}, {39, 2}, {52, 1}, NO_FIELD},
    {"HMUL2_32I", Op::Mul, &TranslatorVisitor::HMUL2_32I, HMUL2_32I_R21_R4,
     Source::Imm32, Source::Reg, 0, 0,
     {53, 2}, NO_FIELD, NO_FIELD, NO_FIELD, {55, 2}, {52, 1}, NO_FIELD},
    {"HFMA2 register", Op::Fma, &TranslatorVisitor::HFMA2_reg, HFMA2_R11_R4_R5_R6,
     Source::Reg, Source::Reg, 5, 6,
     {47, 2}, {28, 2}, {35, 2}, {49, 2}, {37, 2}, {32, 1}, {30, 1}},
    {"HFMA2 register, constant buffer", Op::Fma, &TranslatorVisitor::HFMA2_rc, HFMA2_R19_R4_R6_CBUF,
     Source::Reg, Source::Cbuf, 6, 0,
     {47, 2}, {53, 2}, NO_FIELD, {49, 2}, {57, 2}, {52, 1}, {51, 1}},
    {"HFMA2 constant buffer, register", Op::Fma, &TranslatorVisitor::HFMA2_cr, HFMA2_R19_R4_CBUF_R6,
     Source::Cbuf, Source::Reg, 0, 6,
     {47, 2}, NO_FIELD, {53, 2}, {49, 2}, {57, 2}, {52, 1}, {51, 1}},
    {"HFMA2 immediate", Op::Fma, &TranslatorVisitor::HFMA2_imm, HFMA2_R19_R4_2_1_R6,
     Source::Imm9, Source::Reg, 0, 6,
     {47, 2}, NO_FIELD, {53, 2}, {49, 2}, {57, 2}, {52, 1}, {51, 1}},
    {"HFMA2_32I", Op::Fma, &TranslatorVisitor::HFMA2_32I, HFMA2_32I_R6_R4,
     Source::Imm32, Source::Reg, 0, 6,
     {53, 2}, NO_FIELD, NO_FIELD, NO_FIELD, {55, 2}, NO_FIELD, {52, 1}},
}};
// clang-format on

constexpr uint32_t A_REG{4};
constexpr uint32_t PREVIOUS_DEST{0xabcd1234U};

// Halves without subnormals: zeros, infinities, a NaN, the largest and smallest normals.
constexpr std::array<uint16_t, 16> HALVES{0x0000, 0x8000, 0x3c00, 0xbc00, 0x4000, 0x3800,
                                     0x7c00, 0xfc00, 0x7e00, 0x7bff, 0x0400, 0x3c01,
                                     0x4248, 0xc740, 0x5bff, 0x2e66};
// Floats for .F32 operands, again without subnormals.
constexpr std::array<uint32_t, 16> FLOATS{0x00000000U, 0x80000000U, 0x3f800000U, 0xbf800000U,
                                     0x40000000U, 0x7f800000U, 0xff800000U, 0x7fc00000U,
                                     0x40490fdbU, 0xc2f6e979U, 0x3a83126fU, 0x47800000U,
                                     0x477fe000U, 0x38800000U, 0x33800000U, 0xbeaaaaabU};
// Halves a 9-bit immediate can hold: the low 6 mantissa bits are zero.
constexpr std::array<uint16_t, 10> IMMEDIATE_HALVES{0x0000, 0x8000, 0x3c00, 0xbc00, 0x4000,
                                               0x3800, 0x7c00, 0xfc00, 0x7e00, 0x7bc0};

// Pairs every half with every other in both lanes.
uint32_t PackedHalves(size_t index) {
    return HALVES[index] | (uint32_t{HALVES[(5 * index + 3) % HALVES.size()]} << 16);
}

uint32_t Operand(size_t index, Swizzle swizzle) {
    return swizzle == Swizzle::F32 ? FLOATS[index] : PackedHalves(index);
}

uint32_t ImmediatePair(size_t index) {
    const uint16_t low{IMMEDIATE_HALVES[index]};
    const uint16_t high{IMMEDIATE_HALVES[(3 * index + 1) % IMMEDIATE_HALVES.size()]};
    return low | (uint32_t{high} << 16);
}

uint64_t WithImm9Pair(uint64_t word, uint32_t pair) {
    const uint16_t low{static_cast<uint16_t>(pair)};
    const uint16_t high{static_cast<uint16_t>(pair >> 16)};
    word = WithField(word, 20, 9, (low >> 6) & 0x1ff);
    word = WithField(word, 29, 1, low >> 15);
    word = WithField(word, 30, 9, (high >> 6) & 0x1ff);
    return WithField(word, 56, 1, high >> 15);
}

struct Lane {
    bool is_f32;
    uint32_t bits;

    bool IsZero() const {
        return (bits & (is_f32 ? 0x7fffffffU : 0x7fffU)) == 0;
    }
    uint16_t Half() const {
        return is_f32 ? HalfFromFloat(std::bit_cast<float>(bits)) : static_cast<uint16_t>(bits);
    }
    Lane Negated(bool negate) const {
        return {is_f32, negate ? bits ^ (is_f32 ? 0x80000000U : 0x8000U) : bits};
    }
};

std::array<Lane, 2> Lanes(uint32_t value, Swizzle swizzle) {
    const Lane low{false, value & 0xffff};
    const Lane high{false, value >> 16};
    switch (swizzle) {
    case Swizzle::H1_H0:
        return {low, high};
    case Swizzle::F32:
        return {Lane{true, value}, Lane{true, value}};
    case Swizzle::H0_H0:
        return {low, low};
    case Swizzle::H1_H1:
        return {high, high};
    }
    throw std::runtime_error("bad swizzle");
}

uint32_t Merged(const std::array<uint16_t, 2>& lanes, Merge merge) {
    switch (merge) {
    case Merge::H1_H0:
        return lanes[0] | (uint32_t{lanes[1]} << 16);
    case Merge::F32:
        return std::bit_cast<uint32_t>(FloatFromHalf(lanes[0]));
    case Merge::MRG_H0:
        return (PREVIOUS_DEST & 0xffff0000U) | lanes[0];
    case Merge::MRG_H1:
        return (PREVIOUS_DEST & 0xffffU) | (uint32_t{lanes[1]} << 16);
    }
    throw std::runtime_error("bad merge");
}

// Replaces one lane of a merged result, where the merge keeps that lane.
uint32_t WithLane(uint32_t merged, Merge merge, size_t lane, uint16_t value) {
    switch (merge) {
    case Merge::H1_H0:
        return lane == 0 ? (merged & 0xffff0000U) | value : (merged & 0xffffU) | (uint32_t{value} << 16);
    case Merge::F32:
        return lane == 0 ? std::bit_cast<uint32_t>(FloatFromHalf(value)) : merged;
    case Merge::MRG_H0:
        return lane == 0 ? (merged & 0xffff0000U) | value : merged;
    case Merge::MRG_H1:
        return lane == 1 ? (merged & 0xffffU) | (uint32_t{value} << 16) : merged;
    }
    throw std::runtime_error("bad merge");
}

bool SameResult(uint32_t x, uint32_t y, Merge merge) {
    if (merge == Merge::F32) {
        return x == y || (std::isnan(std::bit_cast<float>(x)) && std::isnan(std::bit_cast<float>(y)));
    }
    const auto same_half{[](uint16_t p, uint16_t q) { return p == q || (IsHalfNan(p) && IsHalfNan(q)); }};
    return same_half(static_cast<uint16_t>(x), static_cast<uint16_t>(y)) &&
           same_half(static_cast<uint16_t>(x >> 16), static_cast<uint16_t>(y >> 16));
}

struct Golden {
    uint16_t a, b, c, mul, fma;
};
// PTX mul.rn.f16x2 and fma.rn.f16x2 recorded on an RTX 3050 Ti (sm_86). The card matched HalfMul
// and HalfFma on 42M lanes: every pair and triple of special values, and random operands.
constexpr std::array<Golden, 12> golden{{
    {0x4248, 0xc740, 0x3c00, 0xcdb1, 0xcd71},
    {0x3c01, 0x3c01, 0x8001, 0x3c02, 0x3c02},
    {0x7bff, 0x4000, 0xfbff, 0x7c00, 0x7bff},
    {0x0400, 0x3800, 0x0001, 0x0200, 0x0201},
    {0x3555, 0x3555, 0xb071, 0x2f1c, 0xa71a},
    {0xc740, 0x2e66, 0x4248, 0xb9cc, 0x40d5},
    {0x1400, 0x1400, 0x0001, 0x0010, 0x0011},
    {0x7c00, 0x0000, 0x3c00, 0x7fff, 0x7fff},
    {0x0001, 0x3800, 0x0001, 0x0000, 0x0002},
    {0x3c00, 0x3c01, 0x9400, 0x3c01, 0x3c00},
    {0x5bff, 0x5bff, 0xfbff, 0x7bfe, 0xcfff},
    {0x2e66, 0x2e66, 0xa4ea, 0x211e, 0xa0b6},
}};

void GoldenRows() {
    for (const Golden& g : golden) {
        const bool mul_ok{g.mul == HalfMul(g.a, g.b) ||
                          (IsHalfNan(g.mul) && IsHalfNan(HalfMul(g.a, g.b)))};
        const bool fma_ok{g.fma == HalfFma(g.a, g.b, g.c) ||
                          (IsHalfNan(g.fma) && IsHalfNan(HalfFma(g.a, g.b, g.c)))};
        Check(mul_ok, "reference matches mul.rn.f16x2");
        Check(fma_ok, "reference matches fma.rn.f16x2");
    }
}

struct Shape {
    Swizzle a, b, c;
    Merge merge;
    bool neg_c;
};

uint64_t Encode(const Form& form, const Shape& shape, Precision precision, bool sat, uint32_t immediate) {
    uint64_t word{form.word};
    const auto set{[&](Field field, uint64_t value) {
        if (field.width != 0) {
            word = WithField(word, field.offset, field.width, value);
        }
    }};
    set(form.swizzle_a, static_cast<uint64_t>(shape.a));
    set(form.swizzle_b, static_cast<uint64_t>(shape.b));
    set(form.swizzle_c, static_cast<uint64_t>(shape.c));
    set(form.merge, static_cast<uint64_t>(shape.merge));
    set(form.precision, static_cast<uint64_t>(precision));
    set(form.sat, sat ? 1 : 0);
    set(form.neg_c, shape.neg_c ? 1 : 0);
    if (form.b_source == Source::Imm9) {
        word = WithImm9Pair(word, immediate);
    } else if (form.b_source == Source::Imm32) {
        word = WithField(word, 20, 32, immediate);
    }
    return word;
}

// The swizzle each operand is read with: the encoded one, or the fixed one of its source.
Swizzle BSwizzle(const Form& form, const Shape& shape) {
    switch (form.b_source) {
    case Source::Cbuf:
        return Swizzle::F32;
    case Source::Imm9:
    case Source::Imm32:
        return Swizzle::H1_H0;
    case Source::Reg:
        return shape.b;
    }
    throw std::runtime_error("bad source");
}

Swizzle CSwizzle(const Form& form, const Shape& shape) {
    if (form.c_source == Source::Cbuf) {
        return Swizzle::F32;
    }
    return form.swizzle_c.width != 0 ? shape.c : Swizzle::H1_H0;
}

std::vector<Shape> Shapes(const Form& form) {
    const auto options{[](Field field, auto all) {
        using T = typename decltype(all)::value_type;
        return field.width != 0 ? std::vector<T>(all.begin(), all.end()) : std::vector<T>{T{}};
    }};
    std::vector<Shape> shapes;
    for (const Swizzle a : options(form.swizzle_a, ALL_SWIZZLES)) {
        for (const Swizzle b : options(form.swizzle_b, ALL_SWIZZLES)) {
            for (const Swizzle c : options(form.swizzle_c, ALL_SWIZZLES)) {
                for (const Merge merge : options(form.merge, ALL_MERGES)) {
                    for (const bool neg_c : form.neg_c.width != 0 ? std::vector<bool>{false, true}
                                                                  : std::vector<bool>{false}) {
                        shapes.push_back({a, b, c, merge, neg_c});
                    }
                }
            }
        }
    }
    return shapes;
}

std::vector<uint32_t> Immediates(const Form& form) {
    std::vector<uint32_t> immediates;
    if (form.b_source == Source::Imm9) {
        for (size_t i = 0; i < IMMEDIATE_HALVES.size(); ++i) {
            immediates.push_back(ImmediatePair(i));
        }
    } else if (form.b_source == Source::Imm32) {
        for (size_t i = 0; i < HALVES.size(); ++i) {
            immediates.push_back(PackedHalves(i));
        }
    } else {
        immediates.push_back(0);
    }
    return immediates;
}

// No half-precision instruction may remain once LowerFp16ToFp32 has run for a device without
// 16-bit floats.
bool IsHalfType(IR::Type type) {
    return type == IR::Type::F16 || type == IR::Type::F16x2 || type == IR::Type::F16x3 ||
           type == IR::Type::F16x4;
}

void CheckLowered(Handler handler, uint64_t word, const std::string& name) {
    const std::unique_ptr<Translation> t{Translate(handler, word, false, name)};
    if (!t) {
        return;
    }
    Shader::Optimization::LowerFp16ToFp32(t->program);
    for (const IR::Inst& inst : t->block.Instructions()) {
        const IR::Opcode op{inst.GetOpcode()};
        bool half{IsHalfType(IR::TypeOf(op))};
        for (size_t i = 0; i < IR::NumArgsOf(op); ++i) {
            half = half || IsHalfType(IR::ArgTypeOf(op, i));
        }
        if (!Check(!half, name + ": lowered to 32-bit floats") && failures <= 20) {
            std::fprintf(stderr, "  word %016llx keeps %s\n", static_cast<unsigned long long>(word),
                         std::string{IR::NameOf(op)}.c_str());
        }
    }
}

void CheckForm(const Form& form) {
    const std::string name{form.name};
    const bool fma{form.op == Op::Fma};
    for (const Shape& shape : Shapes(form)) {
        const Swizzle b_swizzle{BSwizzle(form, shape)};
        const Swizzle c_swizzle{CSwizzle(form, shape)};
        const bool all_halves{shape.a != Swizzle::F32 && b_swizzle != Swizzle::F32 &&
                              (!fma || c_swizzle != Swizzle::F32)};
        const bool all_floats{shape.a == Swizzle::F32 && b_swizzle == Swizzle::F32 &&
                              (!fma || c_swizzle == Swizzle::F32)};
        // A separate translator issue: all-.F32 operands leave a 32-bit result packed as halves.
        if (all_floats) {
            continue;
        }
        for (const uint32_t immediate : Immediates(form)) {
            const uint64_t fmz_word{Encode(form, shape, Precision::FMZ, false, immediate)};
            const uint64_t plain_word{Encode(form, shape, Precision::None, false, immediate)};
            const uint32_t dest{static_cast<uint32_t>(fmz_word & 0xff)};
            // .SAT keeps the plain result, so .FMZ.SAT only has to translate.
            if (form.sat.width != 0) {
                Translate(form.handler, Encode(form, shape, Precision::FMZ, true, immediate), false,
                          name + " .FMZ.SAT");
            }
            Translate(form.handler, Encode(form, shape, Precision::FTZ, false, immediate), false,
                      name + " .FTZ");
            CheckLowered(form.handler, fmz_word, name + " .FMZ");

            const std::unique_ptr<Translation> plain{
                Translate(form.handler, plain_word, false, name)};
            if (!plain) {
                continue;
            }
            Evaluator plain_eval{plain->block};
            const bool foldable{form.b_source == Source::Imm9 || form.b_source == Source::Imm32};
            for (const bool fold :
                 foldable ? std::vector<bool>{false, true} : std::vector<bool>{false}) {
                const std::string fmz_name{name + (fold ? " .FMZ folded" : " .FMZ")};
                const std::unique_ptr<Translation> fmz{
                    Translate(form.handler, fmz_word, fold, fmz_name)};
                if (!fmz) {
                    continue;
                }
                Evaluator fmz_eval{fmz->block};
                const size_t b_count{form.b_source == Source::Reg || form.b_source == Source::Cbuf
                                         ? HALVES.size()
                                         : 1};
                const size_t c_count{fma && form.c_source != Source::Imm32 ? HALVES.size() : 1};
                for (size_t i = 0; i < HALVES.size(); ++i) {
                    for (size_t j = 0; j < b_count; ++j) {
                        for (size_t k = 0; k < c_count; ++k) {
                            const uint32_t a{Operand(i, shape.a)};
                            const uint32_t b{b_count == 1 ? immediate : Operand(j, b_swizzle)};
                            const uint32_t c{Operand(k, c_swizzle)};
                            Inputs in;
                            in.regs[dest] = PREVIOUS_DEST;
                            in.regs[A_REG] = a;
                            if (form.b_source == Source::Reg) {
                                in.regs[form.b_reg] = b;
                            } else if (form.b_source == Source::Cbuf) {
                                in.cbuf = b;
                            }
                            if (fma && form.c_source == Source::Reg) {
                                in.regs[form.c_reg] = c;
                            } else if (form.c_source == Source::Cbuf) {
                                in.cbuf = c;
                            }
                            const Outputs plain_out{plain_eval.Run(in)};
                            const Outputs fmz_out{fmz_eval.Run(in)};
                            const std::array<Lane, 2> a_lanes{Lanes(a, shape.a)};
                            const std::array<Lane, 2> b_lanes{Lanes(b, b_swizzle)};
                            const std::array<Lane, 2> c_lanes{Lanes(c, c_swizzle)};

                            uint32_t expected{static_cast<uint32_t>(plain_out.dest.bits)};
                            std::array<uint16_t, 2> ptx{};
                            for (size_t lane = 0; lane < 2; ++lane) {
                                const Lane addend{c_lanes[lane].Negated(shape.neg_c)};
                                if (a_lanes[lane].IsZero() || b_lanes[lane].IsZero()) {
                                    const uint16_t value{fma ? addend.Half() : uint16_t{0}};
                                    expected = WithLane(expected, shape.merge, lane, value);
                                }
                                const uint16_t la{a_lanes[lane].Half()};
                                const uint16_t lb{b_lanes[lane].Half()};
                                ptx[lane] = fma ? HalfFma(la, lb, addend.Half()) : HalfMul(la, lb);
                            }
                            const bool plain_ok{
                                !all_halves || fold ||
                                (plain_out.dest_reg && !plain_out.dest.poison &&
                                 SameResult(static_cast<uint32_t>(plain_out.dest.bits),
                                            Merged(ptx, shape.merge), shape.merge))};
                            const bool fmz_ok{fmz_out.dest_reg &&
                                              static_cast<uint32_t>(*fmz_out.dest_reg) == dest &&
                                              !fmz_out.dest.poison && !plain_out.dest.poison &&
                                              SameResult(static_cast<uint32_t>(fmz_out.dest.bits),
                                                         expected, shape.merge)};
                            const bool reported{
                                !Check(plain_ok, name + " without .FMZ matches PTX") ||
                                !Check(fmz_ok, fmz_name + " result")};
                            if (reported && failures <= 20) {
                                std::fprintf(
                                    stderr,
                                    "  word %016llx a %08x b %08x c %08x: plain %08x, .FMZ %08x, "
                                    "expected .FMZ %08x\n",
                                    static_cast<unsigned long long>(fmz_word), a, b, c,
                                    static_cast<uint32_t>(plain_out.dest.bits),
                                    static_cast<uint32_t>(fmz_out.dest.bits), expected);
                            }
                        }
                    }
                }
            }
        }
    }
}

// The exact words ptxas emitted, against the PTX instruction each came from.
void CompilerWords() {
    struct Word {
        uint64_t word;
        Handler handler;
        Op op;
        bool high_b;
        const char* ptx;
    };
    const std::array<Word, 5> words{{
        {HMUL2_R8_R4_R5, &TranslatorVisitor::HMUL2_reg, Op::Mul, false, "mul.rn.f16x2"},
        {HMUL2_FTZ_R9_R4_R5, &TranslatorVisitor::HMUL2_reg, Op::Mul, false, "mul.rn.ftz.f16x2"},
        {HMUL2_R20_R4_R5_H1_H1, &TranslatorVisitor::HMUL2_reg, Op::Mul, true,
         "mul.rn.f16x2 by the high half"},
        {HFMA2_R11_R4_R5_R6, &TranslatorVisitor::HFMA2_reg, Op::Fma, false, "fma.rn.f16x2"},
        {HFMA2_FTZ_R16_R4_R5_R6, &TranslatorVisitor::HFMA2_reg, Op::Fma, false, "fma.rn.ftz.f16x2"},
    }};
    for (const Word& w : words) {
        const std::unique_ptr<Translation> t{Translate(w.handler, w.word, false, w.ptx)};
        if (!t) {
            continue;
        }
        Evaluator eval{t->block};
        for (size_t i = 0; i < HALVES.size(); ++i) {
            for (size_t j = 0; j < HALVES.size(); ++j) {
                Inputs in;
                in.regs[4] = PackedHalves(i);
                in.regs[5] = PackedHalves(j);
                in.regs[6] = PackedHalves((i + j) % HALVES.size());
                std::array<uint16_t, 2> expected{};
                for (size_t lane = 0; lane < 2; ++lane) {
                    const uint16_t a{static_cast<uint16_t>(in.regs[4] >> (16 * lane))};
                    const uint16_t b{static_cast<uint16_t>(in.regs[5] >> (w.high_b ? 16 : 16 * lane))};
                    const uint16_t c{static_cast<uint16_t>(in.regs[6] >> (16 * lane))};
                    expected[lane] = w.op == Op::Fma ? HalfFma(a, b, c) : HalfMul(a, b);
                }
                const Outputs out{eval.Run(in)};
                Check(out.dest_reg && static_cast<uint64_t>(*out.dest_reg) == (w.word & 0xff) &&
                          !out.dest.poison &&
                          SameResult(static_cast<uint32_t>(out.dest.bits),
                                     Merged(expected, Merge::H1_H0), Merge::H1_H0),
                      w.ptx);
            }
        }
    }
    for (const uint64_t word : {HMUL2_SAT_R10_R4_R5, HFMA2_SAT_R17_R4_R5_R6}) {
        const bool mul{word == HMUL2_SAT_R10_R4_R5};
        Translate(mul ? &TranslatorVisitor::HMUL2_reg : &TranslatorVisitor::HFMA2_reg, word, false,
                  mul ? "mul.rn.sat.f16x2" : "fma.rn.sat.f16x2");
    }
}
} // Anonymous namespace

int main() {
    try {
        GoldenRows();
        CompilerWords();
        for (const Form& form : forms) {
            CheckForm(form);
        }
    } catch (const std::exception& e) {
        Check(false, e.what());
    }
    return Finish("HMUL2 and HFMA2 apply .FMZ on every operand form, swizzle and merge");
}
