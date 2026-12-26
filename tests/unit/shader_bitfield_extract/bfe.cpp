// SPDX-License-Identifier: GPL-2.0-or-later
// Maxwell BFE against the PTX ISA definition of bfe. ptxas -arch=sm_50 compiles PTX bfe to one
// BFE whose second operand holds the position in bits 0-7 and the length in bits 8-15, so BFE
// returns what PTX bfe does:
//   sign = signed && len != 0 ? a[min(pos + len - 1, 31)] : 0
//   d[i] = i < len && pos + i <= 31 ? a[pos + i] : sign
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

// Words from ptxas -arch=sm_50 for PTX bfe with register and immediate operands, and for brev.
constexpr uint64_t BFE_U32_R0_R0_R5{0x5c00000000570000ULL};          // BFE.U32 R0, R0, R5
constexpr uint64_t BFE_R0_R0_R5{0x5c01000000570000ULL};              // BFE R0, R0, R5
constexpr uint64_t BFE_R0_R0_0xd05{0x38010000d0570000ULL};           // BFE R0, R0, 0xd05
constexpr uint64_t BFE_U32_BREV_R0_R0_0x2000{0x3800010200070000ULL}; // BFE.U32.BREV R0, R0, 0x2000
constexpr uint64_t BFE_U32_IMM{0x3800000000070000ULL};               // BFE.U32 R0, R0, 0x0
constexpr uint64_t BFE_CBUF_U32{0x4c00000000070000ULL};              // BFE.U32 R0, R0, c[0x0][0x0]
constexpr uint64_t BREV{1ULL << 40};
constexpr uint64_t CC{1ULL << 47};
constexpr uint64_t SIGNED{1ULL << 48};

uint64_t Immediate(uint64_t word, uint32_t packed) {
    return (word & ~(0x7ffffULL << 20)) | (uint64_t{packed} << 20);
}

uint32_t Reverse(uint32_t value) {
    uint32_t result{};
    for (uint32_t bit = 0; bit < 32; ++bit) {
        result |= ((value >> bit) & 1) << (31 - bit);
    }
    return result;
}

// The PTX ISA "Semantics" of bfe.u32/bfe.s32, bit by bit. Bits 16-31 of the operand are unused.
uint32_t Reference(uint32_t a, uint32_t packed, bool is_signed) {
    const uint32_t pos{packed & 0xff};
    const uint32_t len{(packed >> 8) & 0xff};
    uint32_t sign{};
    if (is_signed && len != 0) {
        sign = (a >> std::min(pos + len - 1, 31U)) & 1;
    }
    uint32_t d{};
    for (uint32_t i = 0; i <= 31; ++i) {
        const uint32_t bit{i < len && pos + i <= 31 ? (a >> (pos + i)) & 1 : sign};
        d |= bit << i;
    }
    return d;
}

struct Golden {
    uint32_t a, pos, len, u, s;
};
// PTX bfe.u32/bfe.s32 recorded on an RTX 3050 Ti (sm_86). The card matched Reference on every
// position and length 0-255 for 32 values of a, and on 4M random operands.
constexpr std::array<Golden, 30> golden{{
    {0x12345678U, 4, 8, 0x00000067U, 0x00000067U},
    {0x87654321U, 20, 12, 0x00000876U, 0xfffff876U},
    {0xdeadbeefU, 28, 8, 0x0000000dU, 0xfffffffdU},
    {0x87654321U, 8, 24, 0x00876543U, 0xff876543U},
    {0x87654321U, 8, 25, 0x00876543U, 0xff876543U},
    {0x80000000U, 16, 32, 0x00008000U, 0xffff8000U},
    {0x7fffffffU, 16, 32, 0x00007fffU, 0x00007fffU},
    {0x80000000U, 31, 1, 0x00000001U, 0xffffffffU},
    {0x80000000U, 31, 255, 0x00000001U, 0xffffffffU},
    {0x80000000U, 32, 1, 0x00000000U, 0xffffffffU},
    {0x7fffffffU, 32, 1, 0x00000000U, 0x00000000U},
    {0x80000000U, 40, 3, 0x00000000U, 0xffffffffU},
    {0xffffffffU, 255, 255, 0x00000000U, 0xffffffffU},
    {0xffffffffU, 255, 0, 0x00000000U, 0x00000000U},
    {0xffffffffU, 0, 0, 0x00000000U, 0x00000000U},
    {0xffffffffU, 0, 32, 0xffffffffU, 0xffffffffU},
    {0xffffffffU, 0, 33, 0xffffffffU, 0xffffffffU},
    {0xffffffffU, 0, 255, 0xffffffffU, 0xffffffffU},
    {0x55555555U, 1, 31, 0x2aaaaaaaU, 0x2aaaaaaaU},
    {0xaaaaaaaaU, 1, 31, 0x55555555U, 0xd5555555U},
    {0xaaaaaaaaU, 0, 31, 0x2aaaaaaaU, 0x2aaaaaaaU},
    {0xaaaaaaaaU, 3, 200, 0x15555555U, 0xf5555555U},
    {0x40000000U, 30, 2, 0x00000001U, 0x00000001U},
    {0x40000000U, 30, 3, 0x00000001U, 0x00000001U},
    {0xc0000000U, 30, 1, 0x00000001U, 0xffffffffU},
    {0x62649c73U, 2, 251, 0x1899271cU, 0x1899271cU},
    {0xfa82262eU, 156, 100, 0x00000000U, 0xffffffffU},
    {0x288dd0a5U, 33, 253, 0x00000000U, 0x00000000U},
    {0x884507eaU, 237, 217, 0x00000000U, 0xffffffffU},
    {0x82df805eU, 96, 171, 0x00000000U, 0xffffffffU},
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
                Check(step.reg == IR::Reg::R0, "BFE writes its destination register");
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
            case IR::Opcode::BitFieldUExtract:
            case IR::Opcode::BitFieldSExtract: {
                const uint32_t base{arg(0).bits};
                const uint32_t offset{arg(1).bits};
                const uint32_t count{arg(2).bits};
                if (offset > 32 || count > 32 || offset + count > 32) {
                    result.poison = true;
                } else if (count != 0) {
                    const uint32_t field{(base >> offset) & (~0U >> (32 - count))};
                    const uint32_t sign_bit{1U << (count - 1)};
                    const bool is_signed{step.opcode == IR::Opcode::BitFieldSExtract};
                    result.bits = is_signed ? (field ^ sign_bit) - sign_bit : field;
                }
                break;
            }
            case IR::Opcode::BitFieldInsert: {
                const uint32_t offset{arg(2).bits};
                const uint32_t count{arg(3).bits};
                if (offset > 32 || count > 32 || offset + count > 32) {
                    result.poison = true;
                } else {
                    const uint32_t mask{count == 0 ? 0U : (~0U >> (32 - count)) << offset};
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
            case IR::Opcode::BitReverse32:
                result.bits = Reverse(arg(0).bits);
                break;
            case IR::Opcode::IAdd32:
                result.bits = arg(0).bits + arg(1).bits;
                break;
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
                throw std::runtime_error("unexpected opcode in BFE translation");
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
        case 0x5c0:
            visitor.BFE_reg(word);
            break;
        case 0x4c0:
            visitor.BFE_cbuf(word);
            break;
        default:
            visitor.BFE_imm(word);
            break;
        }
        if (fold) {
            program.blocks.push_back(&block);
            program.post_order_blocks.push_back(&block);
            Shader::Optimization::ConstantPropagationPass(env, program);
        }
    }
};

const std::vector<uint32_t>& Bases() {
    static const std::vector<uint32_t> bases{[] {
        std::vector<uint32_t> values{0, 1, 0x7fffffffU, 0x80000000U, 0xffffffffU,
                                0x55555555U, 0xaaaaaaaaU, 0x87654321U};
        uint32_t state{0xbfe};
        for (int i = 0; i < 4; ++i) {
            state = state * 1664525U + 1013904223U;
            values.push_back(state);
        }
        return values;
    }()};
    return bases;
}

void CheckResult(const Outputs& out, uint32_t expected, bool cc, const char* form, uint64_t word, uint32_t base,
                 uint32_t packed) {
    if (!out.wrote_dest || out.dest.poison || out.dest.bits != expected) {
        Check(false, form);
        if (failures <= 20) {
            std::fprintf(stderr, "  word %016llx a %08x pos %u len %u: expected %08x, got %08x%s\n",
                         static_cast<unsigned long long>(word), base, packed & 0xff,
                         (packed >> 8) & 0xff, expected, out.dest.bits,
                         out.dest.poison ? " (poison: SPIR-V extract out of range)" : "");
        }
    }
    if (!cc) {
        Check(!out.zero && !out.sign && !out.carry && !out.overflow, "flags only with .CC");
        return;
    }
    // .CC: zero and sign of the result, carry and overflow cleared. This is nxemu's model; ptxas
    // never emits BFE.CC, so there is no hardware result to compare with.
    Check(out.zero && !out.zero->poison && out.zero->bits == (out.dest.bits == 0), "zero flag");
    Check(out.sign && !out.sign->poison && out.sign->bits == (out.dest.bits >> 31), "sign flag");
    Check(out.carry && out.carry->bits == 0 && out.overflow && out.overflow->bits == 0,
          "carry and overflow flags cleared");
}

// Register operand: every position and length, with and without bits 16-31 set. .BREV reverses
// the source before the extract; ptxas only confirms this for position 0 and length 32.
void RegisterForm() {
    for (const uint64_t sign : {uint64_t{0}, SIGNED}) {
        for (const uint64_t brev : {uint64_t{0}, BREV}) {
            for (const uint64_t cc : {uint64_t{0}, CC}) {
                const bool is_signed{sign != 0};
                const uint64_t word{BFE_U32_R0_R0_R5 | sign | brev | cc};
                Translation t{word, false};
                Evaluator eval{t.block};
                std::array<uint32_t, 256> regs{};
                uint32_t junk{0x1234};
                for (const uint32_t base : Bases()) {
                    const uint32_t a{brev ? Reverse(base) : base};
                    for (uint32_t packed = 0; packed < 0x10000; ++packed) {
                        junk = junk * 1664525U + 1013904223U;
                        regs[0] = base;
                        regs[5] = packed | (packed & 1 ? junk & 0xffff0000U : 0);
                        CheckResult(eval.Run(regs, 0), Reference(a, packed, is_signed), cc != 0,
                                    "register operand result", word, base, packed);
                    }
                }
            }
        }
    }
}

// Immediate operand: every position and length, as translated and after constant folding.
void ImmediateForm() {
    std::array<uint32_t, 256> regs{};
    for (const uint64_t sign : {uint64_t{0}, SIGNED}) {
        for (uint32_t packed = 0; packed < 0x10000; ++packed) {
            const uint64_t word{Immediate(BFE_U32_IMM, packed) | sign};
            for (const bool fold : {false, true}) {
                Translation t{word, fold};
                Evaluator eval{t.block};
                for (const uint32_t base : Bases()) {
                    regs[0] = base;
                    CheckResult(eval.Run(regs, 0), Reference(base, packed, sign != 0), false,
                                fold ? "folded immediate result" : "immediate operand result",
                                word, base, packed);
                }
                if (fold) {
                    // A constant field folds to a single extract.
                    size_t extracts{};
                    size_t others{};
                    for (const IR::Inst& inst : t.block.Instructions()) {
                        // Folded instructions remain as identities of their constants.
                        if (!inst.HasUses() || inst.GetOpcode() == IR::Opcode::Identity) {
                            continue;
                        }
                        switch (inst.GetOpcode()) {
                        case IR::Opcode::BitFieldUExtract:
                        case IR::Opcode::BitFieldSExtract:
                            ++extracts;
                            break;
                        case IR::Opcode::GetRegister:
                            break;
                        default:
                            ++others;
                        }
                    }
                    Check(extracts <= 1 && others == 0, "a constant field folds to one extract");
                }
            }
        }
    }
}

void ConstantBufferForm() {
    for (const uint64_t sign : {uint64_t{0}, SIGNED}) {
        const uint64_t word{BFE_CBUF_U32 | sign};
        Translation t{word, false};
        Evaluator eval{t.block};
        std::array<uint32_t, 256> regs{};
        for (const uint32_t base : Bases()) {
            regs[0] = base;
            for (uint32_t packed = 0; packed < 0x10000; packed += 7) {
                CheckResult(eval.Run(regs, packed), Reference(base, packed, sign != 0), false,
                            "constant buffer operand result", word, base, packed);
            }
        }
    }
}

// The exact words ptxas emitted for sm_50.
void CompilerWords() {
    std::array<uint32_t, 256> regs{};
    for (const uint32_t base : Bases()) {
        regs[0] = base;
        regs[5] = 0x0d05;
        Translation u{BFE_U32_R0_R0_R5, false};
        Translation s{BFE_R0_R0_R5, false};
        Translation imm{BFE_R0_R0_0xd05, false};
        Translation brev{BFE_U32_BREV_R0_R0_0x2000, false};
        Check(Evaluator{u.block}.Run(regs, 0).dest.bits == ((base >> 5) & 0x1fff), "BFE.U32");
        Check(Evaluator{s.block}.Run(regs, 0).dest.bits ==
                  static_cast<uint32_t>(static_cast<int32_t>(base << 14) >> 19),
              "BFE");
        Check(Evaluator{imm.block}.Run(regs, 0).dest.bits ==
                  static_cast<uint32_t>(static_cast<int32_t>(base << 14) >> 19),
              "BFE with an immediate");
        // ptxas uses BFE.U32.BREV with position 0 and length 32 for PTX brev.b32.
        Check(Evaluator{brev.block}.Run(regs, 0).dest.bits == Reverse(base), "BFE.U32.BREV");
    }
}
} // Anonymous namespace

int main() {
    try {
        for (const Golden& g : golden) {
            Check(Reference(g.a, g.pos | (g.len << 8), false) == g.u, "reference matches bfe.u32");
            Check(Reference(g.a, g.pos | (g.len << 8), true) == g.s, "reference matches bfe.s32");
        }
        CompilerWords();
        RegisterForm();
        ImmediateForm();
        ConstantBufferForm();
    } catch (const std::exception& e) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", e.what());
    }
    if (failures != 0) {
        std::fprintf(stderr, "%u failures\n", failures);
        return 1;
    }
    std::puts("BFE matches PTX bfe for every position and length");
    return 0;
}
