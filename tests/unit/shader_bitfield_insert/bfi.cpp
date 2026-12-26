// SPDX-License-Identifier: GPL-2.0-or-later
// Maxwell BFI against the PTX ISA definition of bfi. ptxas -arch=sm_50 compiles PTX bfi to one
// BFI whose second operand holds the position in bits 0-7 and the length in bits 8-15, so BFI
// returns what PTX bfi does:
//   f = b; for (i = 0; i < len && pos + i <= 31; ++i) f[pos + i] = a[i];
// The translated IR is evaluated with SPIR-V's rules, where an extract or insert whose offset,
// count or their sum passes 32 is poison, and only a select may discard a poison value.
#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;

class Environment final : public Shader::Environment {
public:
    uint64_t ReadInstruction(uint32_t) override { return 0; }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override { return 0; }
    Shader::TextureType ReadTextureType(uint32_t) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
        return Shader::TexturePixelFormat::R32_UINT;
    }
    bool IsTexturePixelFormatInteger(uint32_t) override { return true; }
    uint32_t ReadViewportTransformState() override { return 1; }
    uint32_t TextureBoundBuffer() const override { return 0; }
    uint32_t LocalMemorySize() const override { return 0; }
    uint32_t SharedMemorySize() const override { return 0; }
    std::array<uint32_t, 3> WorkgroupSize() const override { return {1, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override { return {}; }
    void Dump(uint64_t, uint64_t) override {}
};

unsigned failures{};
void Check(bool ok, const char* label) {
    if (!ok && ++failures <= 20) {
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

// Words from ptxas -arch=sm_50 for PTX bfi. The operands are insert, packed field, base.
constexpr uint64_t BFI_R0_R0_R6_R5{0x5bf0028000670000ULL};       // BFI R0, R0, R6, R5
constexpr uint64_t BFI_R0_R0_0xd05_R5{0x36f00280d0570000ULL};    // BFI R0, R0, 0xd05, R5
constexpr uint64_t BFI_R0_R0_0x1414_R5{0x36f0028141470000ULL};   // BFI R0, R0, 0x1414, R5
constexpr uint64_t BFI_R0_R0_R5_CBUF{0x53f0028800070000ULL};     // BFI R0, R0, R5, c[0x2][0x0]
constexpr uint64_t BFI_R0_R0_CBUF_R5{0x4bf0028000070000ULL};     // BFI R0, R0, c[0x0][0x0], R5
constexpr uint64_t CC{1ULL << 47};

constexpr size_t INSERT_REG{0};
constexpr size_t BASE_REG{5};
constexpr size_t FIELD_REG{6};
constexpr size_t RC_FIELD_REG{5};

uint64_t Immediate(uint64_t word, uint32_t packed) {
    return (word & ~(0x7ffffULL << 20)) | (uint64_t{packed} << 20);
}

// The PTX ISA "Semantics" of bfi.b32, bit by bit. Bits 16-31 of the operand are unused.
uint32_t Reference(uint32_t a, uint32_t b, uint32_t packed) {
    const uint32_t pos{packed & 0xff};
    const uint32_t len{(packed >> 8) & 0xff};
    uint32_t f{b};
    for (uint32_t i = 0; i < len && pos + i <= 31; ++i) {
        f = (f & ~(1U << (pos + i))) | (((a >> i) & 1) << (pos + i));
    }
    return f;
}

struct Golden {
    uint32_t a, b, pos, len, f;
};
// PTX bfi.b32 recorded on an RTX 3050 Ti (sm_86). The card matched Reference on every position
// and length 0-255 for 32 pairs of a and b, and on 4M random operands.
constexpr std::array<Golden, 30> golden{{
    {0xffffffffU, 0x00000000U, 4, 8, 0x00000ff0U},
    {0xffffffffU, 0x00000000U, 20, 12, 0xfff00000U},
    {0xffffffffU, 0x00000000U, 28, 8, 0xf0000000U},
    {0xffffffffU, 0x00000000U, 20, 20, 0xfff00000U},
    {0xffffffffU, 0x00000000U, 31, 1, 0x80000000U},
    {0xffffffffU, 0x00000000U, 31, 255, 0x80000000U},
    {0xffffffffU, 0x00000000U, 32, 1, 0x00000000U},
    {0xffffffffU, 0x00000000U, 32, 0, 0x00000000U},
    {0xffffffffU, 0x00000000U, 0, 0, 0x00000000U},
    {0xffffffffU, 0x00000000U, 0, 32, 0xffffffffU},
    {0xffffffffU, 0x00000000U, 0, 33, 0xffffffffU},
    {0xffffffffU, 0x00000000U, 1, 32, 0xfffffffeU},
    {0x00000000U, 0xffffffffU, 16, 32, 0x0000ffffU},
    {0x00000000U, 0xffffffffU, 0, 255, 0x00000000U},
    {0x00000000U, 0xffffffffU, 255, 255, 0xffffffffU},
    {0x55555555U, 0xaaaaaaaaU, 3, 200, 0xaaaaaaaaU},
    {0x55555555U, 0xaaaaaaaaU, 30, 2, 0x6aaaaaaaU},
    {0x55555555U, 0xaaaaaaaaU, 30, 3, 0x6aaaaaaaU},
    {0x12345678U, 0x87654321U, 5, 13, 0x8766cf01U},
    {0x12345678U, 0x87654321U, 24, 16, 0x78654321U},
    {0xdeadbeefU, 0x0badf00dU, 8, 24, 0xadbeef0dU},
    {0xdeadbeefU, 0x0badf00dU, 8, 25, 0xadbeef0dU},
    {0xdeadbeefU, 0x0badf00dU, 12, 40, 0xdbeef00dU},
    {0x00000001U, 0x00000000U, 31, 2, 0x80000000U},
    {0x80000001U, 0x7ffffffeU, 1, 31, 0x00000002U},
    {0x0000ffffU, 0xffff0000U, 16, 16, 0xffff0000U},
    {0x0000ffffU, 0xffff0000U, 17, 16, 0xffff0000U},
    {0x32304ff6U, 0xf67bb7b7U, 40, 3, 0xf67bb7b7U},
    {0x26014a42U, 0x464ea744U, 96, 171, 0x464ea744U},
    {0x5900b691U, 0xa79b0824U, 2, 251, 0x6402da44U},
}};

struct Value {
    uint32_t bits;
    bool poison;
};

struct Outputs {
    Value dest{};
    bool wrote_dest{};
    std::optional<Value> zero, sign, carry, overflow;
};

// The block flattened once, so millions of inputs evaluate quickly.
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
                    step.args.push_back({arg.Type() == IR::Type::U1 ? uint32_t{arg.U1()} : arg.U32()});
                } else {
                    step.args.push_back({0, index.at(arg.Inst())});
                }
            }
            index.emplace(&inst, steps.size());
            steps.push_back(step);
        }
        values.resize(steps.size());
    }

    Outputs Run(const std::array<uint32_t, 256>& regs, uint32_t cbuf) {
        Outputs out;
        for (size_t s = 0; s < steps.size(); ++s) {
            const Step& step{steps[s]};
            const auto arg{[&](size_t i) {
                const Operand& op{step.args.at(i)};
                return op.inst ? values[*op.inst] : Value{op.imm, false};
            }};
            const auto any_poison{[&] {
                return std::ranges::any_of(step.args, [&](const Operand& op) {
                    return op.inst && values[*op.inst].poison;
                });
            }};
            Value result{0, any_poison()};
            switch (step.opcode) {
            case IR::Opcode::GetRegister: {
                const bool zero_register{step.reg == IR::Reg::RZ};
                result = {zero_register ? 0U : regs[static_cast<size_t>(step.reg)], false};
                break;
            }
            case IR::Opcode::GetCbufU32:
                result = {cbuf, false};
                break;
            case IR::Opcode::SetRegister:
                Check(step.reg == IR::Reg::R0, "BFI writes its destination register");
                out.dest = arg(0);
                out.wrote_dest = true;
                break;
            case IR::Opcode::SetZFlag:
                out.zero = arg(0);
                break;
            case IR::Opcode::SetSFlag:
                out.sign = arg(0);
                break;
            case IR::Opcode::SetCFlag:
                out.carry = arg(0);
                break;
            case IR::Opcode::SetOFlag:
                out.overflow = arg(0);
                break;
            case IR::Opcode::BitFieldUExtract: {
                const uint32_t offset{arg(1).bits};
                const uint32_t count{arg(2).bits};
                if (offset > 32 || count > 32 || offset + count > 32) {
                    result.poison = true;
                } else if (count != 0) {
                    result.bits = (arg(0).bits >> offset) & (~0U >> (32 - count));
                }
                break;
            }
            case IR::Opcode::BitFieldInsert: {
                const uint32_t offset{arg(2).bits};
                const uint32_t count{arg(3).bits};
                if (offset > 32 || count > 32 || offset + count > 32) {
                    result.poison = true;
                } else if (count == 0) {
                    result.bits = arg(0).bits;
                } else {
                    const uint32_t mask{(~0U >> (32 - count)) << offset};
                    result.bits = (arg(0).bits & ~mask) | ((arg(1).bits << offset) & mask);
                }
                break;
            }
            case IR::Opcode::SelectU32: {
                // A select discards the poison of the value it does not pick.
                const Value picked{arg(0).bits != 0 ? arg(1) : arg(2)};
                result = {picked.bits, arg(0).poison || picked.poison};
                break;
            }
            case IR::Opcode::ISub32:
                result.bits = arg(0).bits - arg(1).bits;
                break;
            case IR::Opcode::IEqual:
                result.bits = arg(0).bits == arg(1).bits;
                break;
            case IR::Opcode::SLessThan:
                result.bits = static_cast<int32_t>(arg(0).bits) < static_cast<int32_t>(arg(1).bits);
                break;
            case IR::Opcode::UGreaterThan:
                result.bits = arg(0).bits > arg(1).bits;
                break;
            case IR::Opcode::UGreaterThanEqual:
                result.bits = arg(0).bits >= arg(1).bits;
                break;
            default:
                throw std::runtime_error("unexpected opcode in BFI translation");
            }
            values[s] = result;
        }
        return out;
    }

private:
    struct Operand {
        uint32_t imm{};
        std::optional<size_t> inst;
    };
    struct Step {
        IR::Opcode opcode;
        std::vector<Operand> args;
        IR::Reg reg{};
    };
    std::vector<Step> steps;
    std::vector<Value> values;
};

struct Translation {
    Shader::ObjectPool<IR::Inst> pool{64};
    IR::Block block{pool};
    IR::Program program;
    Environment env;

    explicit Translation(uint64_t word, bool fold) {
        Shader::Maxwell::TranslatorVisitor visitor{env, block};
        switch (word >> 52) {
        case 0x5bf:
            visitor.BFI_reg(word);
            break;
        case 0x53f:
            visitor.BFI_rc(word);
            break;
        case 0x4bf:
            visitor.BFI_cr(word);
            break;
        default:
            visitor.BFI_imm(word);
            break;
        }
        if (fold) {
            program.blocks.push_back(&block);
            program.post_order_blocks.push_back(&block);
            Shader::Optimization::ConstantPropagationPass(env, program);
        }
    }
};

struct Operands {
    uint32_t insert, base;
};

const std::vector<Operands>& OperandPairs() {
    static const std::vector<Operands> pairs{[] {
        std::vector<Operands> values{{0xffffffffU, 0},          {0, 0xffffffffU},
                                     {0x55555555U, 0xaaaaaaaaU}, {0x12345678U, 0x87654321U},
                                     {0x80000001U, 0x7ffffffeU}};
        uint32_t state{0xbf1};
        for (int i = 0; i < 4; ++i) {
            state = state * 1664525U + 1013904223U;
            const uint32_t insert{state};
            state = state * 1664525U + 1013904223U;
            values.push_back({insert, state});
        }
        return values;
    }()};
    return pairs;
}

void CheckResult(const Outputs& out, uint32_t expected, bool cc, const char* form, uint64_t word,
                 Operands operands, uint32_t packed) {
    if (!out.wrote_dest || out.dest.poison || out.dest.bits != expected) {
        Check(false, form);
        if (failures <= 20) {
            std::fprintf(stderr,
                         "  word %016llx insert %08x base %08x pos %u len %u: expected %08x, "
                         "got %08x%s\n",
                         static_cast<unsigned long long>(word), operands.insert, operands.base,
                         packed & 0xff, (packed >> 8) & 0xff, expected, out.dest.bits,
                         out.dest.poison ? " (poison: SPIR-V insert out of range)" : "");
        }
    }
    if (!cc) {
        Check(!out.zero && !out.sign && !out.carry && !out.overflow, "flags only with .CC");
        return;
    }
    // .CC: zero and sign of the result, carry and overflow cleared. This is nxemu's model; ptxas
    // never emits BFI.CC, so there is no hardware result to compare with.
    Check(out.zero && !out.zero->poison && out.zero->bits == (out.dest.bits == 0), "zero flag");
    Check(out.sign && !out.sign->poison && out.sign->bits == (out.dest.bits >> 31), "sign flag");
    Check(out.carry && out.carry->bits == 0 && out.overflow && out.overflow->bits == 0,
          "carry and overflow flags cleared");
}

// Register operand: every position and length, with and without bits 16-31 set.
void RegisterForm() {
    for (const uint64_t cc : {uint64_t{0}, CC}) {
        const uint64_t word{BFI_R0_R0_R6_R5 | cc};
        Translation t{word, false};
        Evaluator eval{t.block};
        std::array<uint32_t, 256> regs{};
        uint32_t junk{0x1234};
        for (const Operands operands : OperandPairs()) {
            for (uint32_t packed = 0; packed < 0x10000; ++packed) {
                junk = junk * 1664525U + 1013904223U;
                regs[INSERT_REG] = operands.insert;
                regs[BASE_REG] = operands.base;
                regs[FIELD_REG] = packed | (packed & 1 ? junk & 0xffff0000U : 0);
                CheckResult(eval.Run(regs, 0), Reference(operands.insert, operands.base, packed),
                            cc != 0, "register operand result", word, operands, packed);
            }
        }
    }
}

// Immediate operand: every position and length, as translated and after constant folding.
void ImmediateForm() {
    std::array<uint32_t, 256> regs{};
    for (uint32_t packed = 0; packed < 0x10000; ++packed) {
        const uint64_t word{Immediate(BFI_R0_R0_0xd05_R5, packed)};
        for (const bool fold : {false, true}) {
            Translation t{word, fold};
            Evaluator eval{t.block};
            for (const Operands operands : OperandPairs()) {
                regs[INSERT_REG] = operands.insert;
                regs[BASE_REG] = operands.base;
                CheckResult(eval.Run(regs, 0), Reference(operands.insert, operands.base, packed),
                            false, fold ? "folded immediate result" : "immediate operand result",
                            word, operands, packed);
            }
            if (fold) {
                size_t inserts{};
                size_t others{};
                for (const IR::Inst& inst : t.block.Instructions()) {
                    // Folded instructions remain as identities of their constants.
                    if (!inst.HasUses() || inst.GetOpcode() == IR::Opcode::Identity) {
                        continue;
                    }
                    switch (inst.GetOpcode()) {
                    case IR::Opcode::BitFieldInsert:
                        ++inserts;
                        break;
                    case IR::Opcode::GetRegister:
                        break;
                    default:
                        ++others;
                    }
                }
                Check(inserts <= 1 && others == 0, "a constant field folds to one insert");
            }
        }
    }
}

// Constant buffer as the base (rc) or as the field (cr).
void ConstantBufferForms() {
    std::array<uint32_t, 256> regs{};
    Translation base_in_cbuf{BFI_R0_R0_R5_CBUF, false};
    Translation field_in_cbuf{BFI_R0_R0_CBUF_R5, false};
    Evaluator rc{base_in_cbuf.block};
    Evaluator cr{field_in_cbuf.block};
    for (const Operands operands : OperandPairs()) {
        regs[INSERT_REG] = operands.insert;
        for (uint32_t packed = 0; packed < 0x10000; packed += 7) {
            const uint32_t expected{Reference(operands.insert, operands.base, packed)};
            regs[RC_FIELD_REG] = packed;
            CheckResult(rc.Run(regs, operands.base), expected, false,
                        "constant buffer base result", BFI_R0_R0_R5_CBUF, operands, packed);
            regs[BASE_REG] = operands.base;
            CheckResult(cr.Run(regs, packed), expected, false, "constant buffer field result",
                        BFI_R0_R0_CBUF_R5, operands, packed);
        }
    }
}

// The exact words ptxas emitted for sm_50.
void CompilerWords() {
    std::array<uint32_t, 256> regs{};
    for (const Operands operands : OperandPairs()) {
        regs[INSERT_REG] = operands.insert;
        regs[BASE_REG] = operands.base;
        regs[FIELD_REG] = 0x0d05;
        Translation reg{BFI_R0_R0_R6_R5, false};
        Translation imm{BFI_R0_R0_0xd05_R5, false};
        Translation past{BFI_R0_R0_0x1414_R5, false};
        const uint32_t field_5_13{0x1fffU << 5};
        const uint32_t expected{(operands.base & ~field_5_13) | ((operands.insert << 5) & field_5_13)};
        Check(Evaluator{reg.block}.Run(regs, 0).dest.bits == expected, "BFI");
        Check(Evaluator{imm.block}.Run(regs, 0).dest.bits == expected, "BFI with an immediate");
        // PTX bfi with position 20 and length 20 keeps the 12 bits that fit.
        const Value truncated{Evaluator{past.block}.Run(regs, 0).dest};
        Check(!truncated.poison &&
                  truncated.bits == ((operands.base & 0x000fffffU) | (operands.insert << 20)),
              "BFI past bit 31");
    }
}
} // Anonymous namespace

int main() {
    try {
        for (const Golden& g : golden) {
            Check(Reference(g.a, g.b, g.pos | (g.len << 8)) == g.f, "reference matches bfi.b32");
        }
        CompilerWords();
        RegisterForm();
        ImmediateForm();
        ConstantBufferForms();
    } catch (const std::exception& e) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", e.what());
    }
    if (failures != 0) {
        std::fprintf(stderr, "%u failures\n", failures);
        return 1;
    }
    std::puts("BFI matches PTX bfi for every position and length");
    return 0;
}
