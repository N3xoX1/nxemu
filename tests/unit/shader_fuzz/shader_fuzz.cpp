// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Differential SSA IR fuzzer and evaluator for yuzu_shader_recompiler
// optimization passes. Builds randomized single- and multi-block SSA IR programs
// (with integer, bitwise, shift, bitfield, logical, select, IEEE-754 FP32, composite,
// CC pseudo-ops, cbuf loads, and Phi nodes), evaluates them BEFORE and AFTER optimization
// on edge cases and random inputs. Compare exact bits except for NaN payloads.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/bit_cast.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/modifiers.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;
namespace Opt = Shader::Optimization;

class DummyEnv final : public Shader::Environment {
public:
    uint64_t ReadInstruction(uint32_t) override { throw std::runtime_error("ReadInstruction"); }
    uint32_t ReadCbufValue(uint32_t, uint32_t) override { throw std::runtime_error("ReadCbufValue"); }
    Shader::TextureType ReadTextureType(uint32_t) override { throw std::runtime_error("ReadTextureType"); }
    Shader::TexturePixelFormat ReadTexturePixelFormat(uint32_t) override {
        throw std::runtime_error("ReadTexturePixelFormat");
    }
    bool IsTexturePixelFormatInteger(uint32_t) override { throw std::runtime_error("TextureInteger"); }
    uint32_t ReadViewportTransformState() override { throw std::runtime_error("ViewportTransform"); }
    uint32_t TextureBoundBuffer() const override { throw std::runtime_error("TextureBoundBuffer"); }
    uint32_t LocalMemorySize() const override { throw std::runtime_error("LocalMemorySize"); }
    uint32_t SharedMemorySize() const override { throw std::runtime_error("SharedMemorySize"); }
    std::array<uint32_t, 3> WorkgroupSize() const override { throw std::runtime_error("WorkgroupSize"); }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(uint32_t, uint32_t) override {
        return std::nullopt;
    }
    void Dump(uint64_t, uint64_t) override {}
};

void Require(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(msg);
    }
}

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
    uint64_t Next64() {
        uint64_t x = s;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        s = x;
        return x * 0x2545f4914f6cdd1dULL;
    }
    uint32_t Next32() { return static_cast<uint32_t>(Next64() >> 32); }
    uint32_t Range(uint32_t n) { return n == 0 ? 0 : (Next32() % n); }
    bool Coin(uint32_t pct = 50) { return Range(100) < pct; }
};

struct EvalValue {
    enum class Kind : uint8_t { Void, U1, U32, F32, U32x2, F32x2 };
    Kind kind = Kind::Void;
    uint32_t u = 0;
    uint32_t u2 = 0;
    float f = 0.0f;
    float f2 = 0.0f;
    bool b = false;

    static EvalValue MakeU1(bool v) {
        EvalValue e;
        e.kind = Kind::U1;
        e.b = v;
        return e;
    }
    static EvalValue MakeU32(uint32_t v) {
        EvalValue e;
        e.kind = Kind::U32;
        e.u = v;
        return e;
    }
    static EvalValue MakeF32(float v) {
        EvalValue e;
        e.kind = Kind::F32;
        e.f = v;
        return e;
    }
    static EvalValue MakeU32x2(uint32_t a, uint32_t b) {
        EvalValue e;
        e.kind = Kind::U32x2;
        e.u = a;
        e.u2 = b;
        return e;
    }
    static EvalValue MakeF32x2(float a, float b) {
        EvalValue e;
        e.kind = Kind::F32x2;
        e.f = a;
        e.f2 = b;
        return e;
    }
};

struct FlagsState {
    bool zero = false;
    bool sign = false;
    bool carry = false;
    bool overflow = false;
};

struct EvalInputs {
    std::array<uint32_t, 8> cbuf{};
    std::array<float, 8> attr_f{};
    std::array<uint32_t, 8> attr_u{};
    uint32_t path_choice = 0; // selects predecessor for multi-block Phi evaluation
};

bool FloatBitsEquivalent(float a, float b) {
    if (std::isnan(a) && std::isnan(b)) {
        return true;
    }
    return Common::BitCast<uint32_t>(a) == Common::BitCast<uint32_t>(b);
}

bool ValuesEqual(const EvalValue& a, const EvalValue& b) {
    if (a.kind != b.kind) {
        return false;
    }
    switch (a.kind) {
    case EvalValue::Kind::Void:
        return true;
    case EvalValue::Kind::U1:
        return a.b == b.b;
    case EvalValue::Kind::U32:
        return a.u == b.u;
    case EvalValue::Kind::F32:
        return FloatBitsEquivalent(a.f, b.f);
    case EvalValue::Kind::U32x2:
        return a.u == b.u && a.u2 == b.u2;
    case EvalValue::Kind::F32x2:
        return FloatBitsEquivalent(a.f, b.f) && FloatBitsEquivalent(a.f2, b.f2);
    }
    return false;
}

std::vector<EvalValue> EvaluateProgram(const IR::Program& program,
                                       const std::vector<const IR::Block*>& exec_blocks,
                                       const std::vector<const IR::Block*>& prev_blocks,
                                       const EvalInputs& in) {
    std::unordered_map<const IR::Inst*, EvalValue> vals;
    std::unordered_map<const IR::Inst*, FlagsState> flags_map;

    auto resolve = [&](const IR::Value& v) -> EvalValue {
        const IR::Value rv = v.Resolve();
        if (rv.IsImmediate()) {
            switch (rv.Type()) {
            case IR::Type::U1:
                return EvalValue::MakeU1(rv.U1());
            case IR::Type::U32:
                return EvalValue::MakeU32(rv.U32());
            case IR::Type::F32:
                return EvalValue::MakeF32(rv.F32());
            default:
                throw std::runtime_error("Unsupported immediate type in shader_fuzz");
            }
        }
        std::unordered_map<const IR::Inst*, EvalValue>::iterator it = vals.find(rv.Inst());
        if (it == vals.end()) {
            throw std::runtime_error("Unresolved SSA value during shader_fuzz evaluation");
        }
        return it->second;
    };

    std::vector<EvalValue> outputs;
    for (std::size_t bi = 0; bi < exec_blocks.size(); ++bi) {
        const IR::Block* block = exec_blocks[bi];
        const IR::Block* prev = prev_blocks[bi];
        for (const IR::Inst& inst : *block) {
            const IR::Opcode op = inst.GetOpcode();
            switch (op) {
            case IR::Opcode::Void:
                break;
            case IR::Opcode::Identity:
                vals[&inst] = resolve(inst.Arg(0));
                break;
            case IR::Opcode::Reference:
                outputs.push_back(resolve(inst.Arg(0)));
                break;
            case IR::Opcode::Phi: {
                bool found = false;
                for (std::size_t i = 0; i < inst.NumArgs(); ++i) {
                    if (inst.PhiBlock(i) == prev) {
                        vals[&inst] = resolve(inst.Arg(i));
                        found = true;
                        break;
                    }
                }
                Require(found, "Phi predecessor not found");
                break;
            }
            case IR::Opcode::GetCbufU32: {
                const uint32_t bank = resolve(inst.Arg(0)).u;
                const uint32_t off = resolve(inst.Arg(1)).u;
                const uint32_t idx = ((bank * 3u) + (off / 4u)) & 7u;
                vals[&inst] = EvalValue::MakeU32(in.cbuf[idx]);
                break;
            }
            case IR::Opcode::GetCbufF32: {
                const uint32_t bank = resolve(inst.Arg(0)).u;
                const uint32_t off = resolve(inst.Arg(1)).u;
                const uint32_t idx = ((bank * 3u) + (off / 4u)) & 7u;
                vals[&inst] = EvalValue::MakeF32(Common::BitCast<float>(in.cbuf[idx]));
                break;
            }
            case IR::Opcode::GetAttribute: {
                const uint32_t idx = static_cast<uint32_t>(inst.Arg(0).Attribute()) & 7u;
                vals[&inst] = EvalValue::MakeF32(in.attr_f[idx]);
                break;
            }
            case IR::Opcode::GetAttributeU32: {
                const uint32_t idx = static_cast<uint32_t>(inst.Arg(0).Attribute()) & 7u;
                vals[&inst] = EvalValue::MakeU32(in.attr_u[idx]);
                break;
            }
            case IR::Opcode::GetZeroFromOp:
                vals[&inst] = EvalValue::MakeU1(flags_map.at(inst.Arg(0).Inst()).zero);
                break;
            case IR::Opcode::GetSignFromOp:
                vals[&inst] = EvalValue::MakeU1(flags_map.at(inst.Arg(0).Inst()).sign);
                break;
            case IR::Opcode::GetCarryFromOp:
                vals[&inst] = EvalValue::MakeU1(flags_map.at(inst.Arg(0).Inst()).carry);
                break;
            case IR::Opcode::GetOverflowFromOp:
                vals[&inst] = EvalValue::MakeU1(flags_map.at(inst.Arg(0).Inst()).overflow);
                break;
            case IR::Opcode::IAdd32: {
                const uint32_t a = resolve(inst.Arg(0)).u;
                const uint32_t b = resolve(inst.Arg(1)).u;
                const uint64_t wide = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
                const uint32_t r = static_cast<uint32_t>(wide);
                const int32_t sa = static_cast<int32_t>(a);
                const int32_t sb = static_cast<int32_t>(b);
                const int32_t sr = static_cast<int32_t>(r);
                const bool ovf = ((sa >= 0 && sb >= 0 && sr < 0) || (sa < 0 && sb < 0 && sr >= 0));
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, (wide >> 32) != 0, ovf};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::ISub32: {
                const uint32_t a = resolve(inst.Arg(0)).u;
                const uint32_t b = resolve(inst.Arg(1)).u;
                const uint32_t r = a - b;
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, false, false};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::IMul32: {
                const uint32_t r = resolve(inst.Arg(0)).u * resolve(inst.Arg(1)).u;
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, false, false};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::INeg32: {
                const uint32_t a = resolve(inst.Arg(0)).u;
                const uint32_t r = 0U - a;
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::IAbs32: {
                const uint32_t a = resolve(inst.Arg(0)).u;
                const uint32_t r = (a & 0x80000000U) ? (0U - a) : a;
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::BitwiseAnd32: {
                const uint32_t r = resolve(inst.Arg(0)).u & resolve(inst.Arg(1)).u;
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, false, false};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::BitwiseOr32: {
                const uint32_t r = resolve(inst.Arg(0)).u | resolve(inst.Arg(1)).u;
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, false, false};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::BitwiseXor32: {
                const uint32_t r = resolve(inst.Arg(0)).u ^ resolve(inst.Arg(1)).u;
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, false, false};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::BitwiseNot32:
                vals[&inst] = EvalValue::MakeU32(~resolve(inst.Arg(0)).u);
                break;
            case IR::Opcode::ShiftLeftLogical32: {
                const uint32_t a = resolve(inst.Arg(0)).u;
                const uint32_t s = resolve(inst.Arg(1)).u;
                const uint32_t r = s >= 32 ? 0U : (a << s);
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::ShiftRightLogical32: {
                const uint32_t a = resolve(inst.Arg(0)).u;
                const uint32_t s = resolve(inst.Arg(1)).u;
                const uint32_t r = s >= 32 ? 0U : (a >> s);
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::ShiftRightArithmetic32: {
                const int32_t a = static_cast<int32_t>(resolve(inst.Arg(0)).u);
                const uint32_t s = resolve(inst.Arg(1)).u;
                const uint32_t r = static_cast<uint32_t>(a >> std::min(s, 31U));
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::BitFieldUExtract: {
                const uint32_t base = resolve(inst.Arg(0)).u;
                const uint32_t shift = resolve(inst.Arg(1)).u;
                const uint32_t count = resolve(inst.Arg(2)).u;
                uint32_t r = 0;
                if (count > 0 && shift < 32) {
                    const uint32_t w = std::min(count, 32 - shift);
                    r = (base >> shift) & (~0U >> (32 - w));
                }
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, false, false};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::BitFieldSExtract: {
                const uint32_t base = resolve(inst.Arg(0)).u;
                const uint32_t shift = resolve(inst.Arg(1)).u;
                const uint32_t count = resolve(inst.Arg(2)).u;
                uint32_t r = 0;
                if (count > 0) {
                    if (shift >= 32) {
                        r = static_cast<uint32_t>(static_cast<int32_t>(base) >> 31);
                    } else {
                        const uint32_t w = std::min(count, 32 - shift);
                        const uint32_t uval = (base >> shift) & (~0U >> (32 - w));
                        const uint32_t sign_bit = 1U << (w - 1);
                        r = (uval ^ sign_bit) - sign_bit;
                    }
                }
                flags_map[&inst] = {r == 0, (r & 0x80000000U) != 0, false, false};
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::BitFieldInsert: {
                const uint32_t base = resolve(inst.Arg(0)).u;
                const uint32_t ins = resolve(inst.Arg(1)).u;
                const uint32_t offset = resolve(inst.Arg(2)).u;
                const uint32_t bits = resolve(inst.Arg(3)).u;
                uint32_t r = base;
                if (bits > 0 && offset < 32) {
                    const uint32_t w = std::min(bits, 32 - offset);
                    const uint32_t field = w == 32 ? ~0U : (1U << w) - 1U;
                    r = (base & ~(field << offset)) | ((ins & field) << offset);
                }
                vals[&inst] = EvalValue::MakeU32(r);
                break;
            }
            case IR::Opcode::IEqual:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).u == resolve(inst.Arg(1)).u);
                break;
            case IR::Opcode::INotEqual:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).u != resolve(inst.Arg(1)).u);
                break;
            case IR::Opcode::SLessThan:
                vals[&inst] = EvalValue::MakeU1(static_cast<int32_t>(resolve(inst.Arg(0)).u) <
                                                static_cast<int32_t>(resolve(inst.Arg(1)).u));
                break;
            case IR::Opcode::ULessThan:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).u < resolve(inst.Arg(1)).u);
                break;
            case IR::Opcode::SLessThanEqual:
                vals[&inst] = EvalValue::MakeU1(static_cast<int32_t>(resolve(inst.Arg(0)).u) <=
                                                static_cast<int32_t>(resolve(inst.Arg(1)).u));
                break;
            case IR::Opcode::ULessThanEqual:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).u <= resolve(inst.Arg(1)).u);
                break;
            case IR::Opcode::SGreaterThan:
                vals[&inst] = EvalValue::MakeU1(static_cast<int32_t>(resolve(inst.Arg(0)).u) >
                                                static_cast<int32_t>(resolve(inst.Arg(1)).u));
                break;
            case IR::Opcode::UGreaterThan:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).u > resolve(inst.Arg(1)).u);
                break;
            case IR::Opcode::SGreaterThanEqual:
                vals[&inst] = EvalValue::MakeU1(static_cast<int32_t>(resolve(inst.Arg(0)).u) >=
                                                static_cast<int32_t>(resolve(inst.Arg(1)).u));
                break;
            case IR::Opcode::UGreaterThanEqual:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).u >= resolve(inst.Arg(1)).u);
                break;
            case IR::Opcode::LogicalAnd:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).b && resolve(inst.Arg(1)).b);
                break;
            case IR::Opcode::LogicalOr:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).b || resolve(inst.Arg(1)).b);
                break;
            case IR::Opcode::LogicalXor:
                vals[&inst] = EvalValue::MakeU1(resolve(inst.Arg(0)).b != resolve(inst.Arg(1)).b);
                break;
            case IR::Opcode::LogicalNot:
                vals[&inst] = EvalValue::MakeU1(!resolve(inst.Arg(0)).b);
                break;
            case IR::Opcode::SelectU1:
                vals[&inst] =
                    resolve(inst.Arg(0)).b ? resolve(inst.Arg(1)) : resolve(inst.Arg(2));
                break;
            case IR::Opcode::SelectU32:
                vals[&inst] =
                    resolve(inst.Arg(0)).b ? resolve(inst.Arg(1)) : resolve(inst.Arg(2));
                break;
            case IR::Opcode::SelectF32:
                vals[&inst] =
                    resolve(inst.Arg(0)).b ? resolve(inst.Arg(1)) : resolve(inst.Arg(2));
                break;
            case IR::Opcode::FPNeg32:
                vals[&inst] = EvalValue::MakeF32(-resolve(inst.Arg(0)).f);
                break;
            case IR::Opcode::FPAbs32:
                vals[&inst] = EvalValue::MakeF32(std::fabs(resolve(inst.Arg(0)).f));
                break;
            case IR::Opcode::FPAdd32:
                vals[&inst] = EvalValue::MakeF32(resolve(inst.Arg(0)).f + resolve(inst.Arg(1)).f);
                break;
            case IR::Opcode::FPMul32:
                vals[&inst] = EvalValue::MakeF32(resolve(inst.Arg(0)).f * resolve(inst.Arg(1)).f);
                break;
            case IR::Opcode::FPFma32:
                vals[&inst] = EvalValue::MakeF32(
                    std::fmaf(resolve(inst.Arg(0)).f, resolve(inst.Arg(1)).f, resolve(inst.Arg(2)).f));
                break;
            case IR::Opcode::FPSaturate32: {
                const float x = resolve(inst.Arg(0)).f;
                const float r = std::isnan(x) ? 0.0f : std::clamp(x, 0.0f, 1.0f);
                vals[&inst] = EvalValue::MakeF32(r);
                break;
            }
            case IR::Opcode::BitCastF32U32:
                vals[&inst] = EvalValue::MakeF32(Common::BitCast<float>(resolve(inst.Arg(0)).u));
                break;
            case IR::Opcode::BitCastU32F32:
                vals[&inst] = EvalValue::MakeU32(Common::BitCast<uint32_t>(resolve(inst.Arg(0)).f));
                break;
            case IR::Opcode::CompositeConstructU32x2:
                vals[&inst] = EvalValue::MakeU32x2(resolve(inst.Arg(0)).u, resolve(inst.Arg(1)).u);
                break;
            case IR::Opcode::CompositeExtractU32x2: {
                const EvalValue v = resolve(inst.Arg(0));
                const uint32_t idx = resolve(inst.Arg(1)).u;
                vals[&inst] = EvalValue::MakeU32(idx == 0 ? v.u : v.u2);
                break;
            }
            case IR::Opcode::CompositeConstructF32x2:
                vals[&inst] = EvalValue::MakeF32x2(resolve(inst.Arg(0)).f, resolve(inst.Arg(1)).f);
                break;
            case IR::Opcode::CompositeExtractF32x2: {
                const EvalValue v = resolve(inst.Arg(0));
                const uint32_t idx = resolve(inst.Arg(1)).u;
                vals[&inst] = EvalValue::MakeF32(idx == 0 ? v.f : v.f2);
                break;
            }
            default:
                throw std::runtime_error("Unhandled opcode in shader_fuzz evaluator");
            }
        }
    }
    (void)program;
    return outputs;
}

void RunOptPipeline(DummyEnv& env, IR::Program& program) {
    Opt::DeadCodeEliminationPass(program);
    Opt::ConstantPropagationPass(env, program);
    Opt::VerificationPass(program);
    Opt::ConstantPropagationPass(env, program);
    Opt::SsaCsePass(program);
    Opt::DeadCodeEliminationPass(program);
    Opt::VerificationPass(program);
}

std::vector<EvalInputs> BuildTestInputs(Rng& rng) {
    static constexpr std::array<uint32_t, 8> kEdgeU = {
        0U, 1U, 2U, 0x7fffffffU, 0x80000000U, 0xffffffffU, 0x12345678U, 0xdeadbeefU};
    static constexpr std::array<float, 8> kEdgeF = {
        0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -2.5f,
        std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
    std::vector<EvalInputs> set;
    {
        EvalInputs e;
        e.cbuf = kEdgeU;
        e.attr_f = kEdgeF;
        e.attr_u = kEdgeU;
        set.push_back(e);
    }
    {
        EvalInputs e;
        e.cbuf = {0xffffffffU, 0U, 0x80000000U, 1U, 0x55555555U, 0xaaaaaaaaU, 16U, 31U};
        e.attr_f = {std::numeric_limits<float>::quiet_NaN(), 0.0f, -1.0f, 1.0f, 1e-30f, 1e30f, -0.0f, 0.25f};
        e.attr_u = {0U, 0xffffffffU, 31U, 32U, 7U, 15U, 0x7fffffffU, 0x80000000U};
        set.push_back(e);
    }
    for (int k = 0; k < 4; ++k) {
        EvalInputs e;
        for (int i = 0; i < 8; ++i) {
            e.cbuf[i] = rng.Next32();
            e.attr_u[i] = rng.Next32();
            e.attr_f[i] = static_cast<float>(static_cast<int32_t>(rng.Next32() & 0xffffU) - 32768) * 0.125f;
        }
        set.push_back(e);
    }
    return set;
}

void FuzzSingleBlockPrograms(uint64_t seed, int count) {
    Rng rng(seed);
    static constexpr std::array<uint32_t, 10> kImmsU = {0U, 1U, 2U, 4U, 8U, 16U, 31U, 32U, 0xffffU, 0xffffffffU};
    static constexpr std::array<float, 6> kImmsF = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 2.0f};
    const std::vector<EvalInputs> inputs = BuildTestInputs(rng);

    for (int iter = 0; iter < count; ++iter) {
        Shader::ObjectPool<IR::Inst> pool{64};
        IR::Block block{pool};
        IR::Program program;
        program.blocks.push_back(&block);
        program.post_order_blocks.push_back(&block);
        DummyEnv env;

        std::vector<IR::Value> u32s;
        std::vector<IR::Value> f32s;
        std::vector<IR::Value> u1s;

        auto append = [&](IR::Opcode op, std::initializer_list<IR::Value> args) -> IR::Inst& {
            block.AppendNewInst(op, args);
            return block.back();
        };

        // Seed base inputs (including intentional duplicate GetCbuf for CSE testing).
        for (uint32_t i = 0; i < 4; ++i) {
            u32s.push_back(IR::Value{&append(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{i * 4U}})});
            f32s.push_back(IR::Value{&append(IR::Opcode::GetAttribute,
                                             {IR::Value{static_cast<IR::Attribute>(
                                                 static_cast<uint32_t>(IR::Attribute::Generic0X) + i)},
                                              IR::Value{0U}})});
        }
        // Duplicate cbuf load for CSE coverage.
        u32s.push_back(IR::Value{&append(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}})});
        u1s.push_back(IR::Value{&append(IR::Opcode::IEqual, {u32s[0], u32s[1]})});

        auto pick_u32 = [&]() -> IR::Value {
            if (rng.Coin(30)) {
                return IR::Value{kImmsU[rng.Range(static_cast<uint32_t>(kImmsU.size()))]};
            }
            return u32s[rng.Range(static_cast<uint32_t>(u32s.size()))];
        };
        auto pick_f32 = [&]() -> IR::Value {
            if (rng.Coin(30)) {
                return IR::Value{kImmsF[rng.Range(static_cast<uint32_t>(kImmsF.size()))]};
            }
            return f32s[rng.Range(static_cast<uint32_t>(f32s.size()))];
        };
        auto pick_u1 = [&]() -> IR::Value {
            if (rng.Coin(25)) {
                return IR::Value{rng.Coin(50)};
            }
            return u1s[rng.Range(static_cast<uint32_t>(u1s.size()))];
        };

        const int num_ops = 10 + static_cast<int>(rng.Range(18));
        for (int n = 0; n < num_ops; ++n) {
            const uint32_t kind = rng.Range(26);
            IR::FpControl fpc{};
            fpc.no_contraction = rng.Coin(50);

            switch (kind) {
            case 0: {
                IR::Inst& inst = append(IR::Opcode::IAdd32, {pick_u32(), pick_u32()});
                u32s.push_back(IR::Value{&inst});
                if (rng.Coin(35)) {
                    IR::Inst& z = append(IR::Opcode::GetZeroFromOp, {IR::Value{&inst}});
                    if (rng.Coin(50)) u1s.push_back(IR::Value{&z}); // else intentionally dead!
                }
                if (rng.Coin(30)) {
                    IR::Inst& s = append(IR::Opcode::GetSignFromOp, {IR::Value{&inst}});
                    if (rng.Coin(50)) u1s.push_back(IR::Value{&s});
                }
                if (rng.Coin(25)) {
                    IR::Inst& c = append(IR::Opcode::GetCarryFromOp, {IR::Value{&inst}});
                    if (rng.Coin(50)) u1s.push_back(IR::Value{&c});
                }
                if (rng.Coin(20)) {
                    IR::Inst& o = append(IR::Opcode::GetOverflowFromOp, {IR::Value{&inst}});
                    if (rng.Coin(50)) u1s.push_back(IR::Value{&o});
                }
                break;
            }
            case 1:
                u32s.push_back(IR::Value{&append(IR::Opcode::ISub32, {pick_u32(), pick_u32()})});
                break;
            case 2:
                u32s.push_back(IR::Value{&append(IR::Opcode::IMul32, {pick_u32(), pick_u32()})});
                break;
            case 3:
                u32s.push_back(IR::Value{&append(IR::Opcode::INeg32, {pick_u32()})});
                break;
            case 4:
                u32s.push_back(IR::Value{&append(IR::Opcode::IAbs32, {pick_u32()})});
                break;
            case 5: {
                IR::Inst& inst = append(IR::Opcode::BitwiseAnd32, {pick_u32(), pick_u32()});
                u32s.push_back(IR::Value{&inst});
                if (rng.Coin(30)) {
                    IR::Inst& z = append(IR::Opcode::GetZeroFromOp, {IR::Value{&inst}});
                    if (rng.Coin(50)) u1s.push_back(IR::Value{&z});
                }
                break;
            }
            case 6: {
                IR::Inst& inst = append(IR::Opcode::BitwiseOr32, {pick_u32(), pick_u32()});
                u32s.push_back(IR::Value{&inst});
                break;
            }
            case 7: {
                const IR::Value a = pick_u32();
                const IR::Value b = rng.Coin(25) ? a : pick_u32();
                u32s.push_back(IR::Value{&append(IR::Opcode::BitwiseXor32, {a, b})});
                break;
            }
            case 8:
                u32s.push_back(IR::Value{&append(IR::Opcode::BitwiseNot32, {pick_u32()})});
                break;
            case 9:
                u32s.push_back(IR::Value{&append(IR::Opcode::ShiftLeftLogical32,
                                                 {pick_u32(), IR::Value{rng.Range(32)}})});
                break;
            case 10:
                u32s.push_back(IR::Value{&append(IR::Opcode::ShiftRightLogical32,
                                                 {pick_u32(), IR::Value{rng.Range(32)}})});
                break;
            case 11:
                u32s.push_back(IR::Value{&append(IR::Opcode::ShiftRightArithmetic32,
                                                 {pick_u32(), IR::Value{rng.Range(32)}})});
                break;
            case 12: {
                const uint32_t off = rng.Range(33);
                const uint32_t cnt = rng.Range(33 - std::min(off, 32U));
                const IR::Opcode op =
                    rng.Coin(50) ? IR::Opcode::BitFieldUExtract : IR::Opcode::BitFieldSExtract;
                u32s.push_back(
                    IR::Value{&append(op, {pick_u32(), IR::Value{off}, IR::Value{cnt}})});
                break;
            }
            case 13: {
                const uint32_t off = rng.Range(33);
                const uint32_t cnt = rng.Range(33 - std::min(off, 32U));
                u32s.push_back(IR::Value{&append(IR::Opcode::BitFieldInsert,
                                                 {pick_u32(), pick_u32(), IR::Value{off},
                                                  IR::Value{cnt}})});
                break;
            }
            case 14: {
                static constexpr std::array<IR::Opcode, 10> kCmps = {
                    IR::Opcode::IEqual,           IR::Opcode::INotEqual,
                    IR::Opcode::SLessThan,        IR::Opcode::ULessThan,
                    IR::Opcode::SLessThanEqual,   IR::Opcode::ULessThanEqual,
                    IR::Opcode::SGreaterThan,     IR::Opcode::UGreaterThan,
                    IR::Opcode::SGreaterThanEqual, IR::Opcode::UGreaterThanEqual};
                const IR::Value a = pick_u32();
                const IR::Value b = rng.Coin(20) ? a : pick_u32();
                u1s.push_back(IR::Value{&append(kCmps[rng.Range(10)], {a, b})});
                break;
            }
            case 15:
                u1s.push_back(IR::Value{&append(IR::Opcode::LogicalAnd, {pick_u1(), pick_u1()})});
                break;
            case 16:
                u1s.push_back(IR::Value{&append(IR::Opcode::LogicalOr, {pick_u1(), pick_u1()})});
                break;
            case 17:
                u1s.push_back(IR::Value{&append(IR::Opcode::LogicalXor, {pick_u1(), pick_u1()})});
                break;
            case 18:
                u1s.push_back(IR::Value{&append(IR::Opcode::LogicalNot, {pick_u1()})});
                break;
            case 19: {
                const IR::Value a = pick_u32();
                const IR::Value b = rng.Coin(25) ? a : pick_u32();
                u32s.push_back(IR::Value{&append(IR::Opcode::SelectU32, {pick_u1(), a, b})});
                break;
            }
            case 20:
                u1s.push_back(
                    IR::Value{&append(IR::Opcode::SelectU1, {pick_u1(), pick_u1(), pick_u1()})});
                break;
            case 21:
                f32s.push_back(IR::Value{&append(IR::Opcode::FPNeg32, {pick_f32()})});
                break;
            case 22:
                f32s.push_back(IR::Value{&append(IR::Opcode::FPAbs32, {pick_f32()})});
                break;
            case 23: {
                IR::Inst& inst = append(IR::Opcode::FPAdd32, {pick_f32(), pick_f32()});
                inst.SetFlags(fpc);
                f32s.push_back(IR::Value{&inst});
                break;
            }
            case 24: {
                IR::Inst& inst = append(IR::Opcode::FPMul32, {pick_f32(), pick_f32()});
                inst.SetFlags(fpc);
                f32s.push_back(IR::Value{&inst});
                break;
            }
            case 25: {
                IR::Inst& inst =
                    append(IR::Opcode::FPFma32, {pick_f32(), pick_f32(), pick_f32()});
                inst.SetFlags(fpc);
                f32s.push_back(IR::Value{&inst});
                break;
            }
            }
        }

        // Pin the last values of each type as outputs.
        append(IR::Opcode::Reference, {u32s.back()});
        append(IR::Opcode::Reference, {f32s.back()});
        append(IR::Opcode::Reference, {u1s.back()});

        const std::vector<const IR::Block*> exec{&block};
        const std::vector<const IR::Block*> prev{nullptr};
        std::vector<std::vector<EvalValue>> before;
        before.reserve(inputs.size());
        for (const EvalInputs& in : inputs) {
            before.push_back(EvaluateProgram(program, exec, prev, in));
        }

        RunOptPipeline(env, program);

        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const std::vector<EvalValue> after = EvaluateProgram(program, exec, prev, inputs[i]);
            Require(after.size() == before[i].size(), "output count mismatch");
            for (std::size_t j = 0; j < after.size(); ++j) {
                if (!ValuesEqual(before[i][j], after[j])) {
                    std::fprintf(stderr,
                                 "shader_fuzz MISMATCH iter=%d input=%zu out=%zu\n%s\n", iter, i, j,
                                 IR::DumpProgram(program).c_str());
                    throw std::runtime_error("shader_fuzz differential mismatch");
                }
            }
        }
    }
}

void FuzzDiamondPhiPrograms(uint64_t seed, int count) {
    Rng rng(seed);
    const std::vector<EvalInputs> inputs = BuildTestInputs(rng);
    for (int iter = 0; iter < count; ++iter) {
        Shader::ObjectPool<IR::Inst> pool{64};
        IR::Block entry{pool}, left{pool}, right{pool}, merge{pool};
        entry.AddBranch(&left);
        entry.AddBranch(&right);
        left.AddBranch(&merge);
        right.AddBranch(&merge);

        IR::Program program;
        program.blocks = {&entry, &left, &right, &merge};
        program.post_order_blocks = {&merge, &right, &left, &entry};
        DummyEnv env;

        entry.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& c0 = entry.back();
        entry.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{4U}});
        IR::Inst& c1 = entry.back();
        entry.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&c0}, IR::Value{&c1}});
        IR::Inst& sum_entry = entry.back();

        // Duplicate identical expressions inside dominated left/right/merge blocks (tests dominator CSE).
        left.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& c0_l = left.back();
        left.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&c0_l}, IR::Value{&c1}});
        IR::Inst& sum_l = left.back();

        right.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& c0_r = right.back();
        right.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&c0_r}, IR::Value{&c1}});
        IR::Inst& sum_r = right.back();

        // Trivial phi when both branches compute the same value, or distinct phi on odd iters.
        merge.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst& phi = merge.back();
        phi.SetFlags(IR::Type::U32);
        if (rng.Coin(50)) {
            phi.AddPhiOperand(&left, IR::Value{&sum_l});
            phi.AddPhiOperand(&right, IR::Value{&sum_r});
        } else {
            phi.AddPhiOperand(&left, IR::Value{&sum_l});
            phi.AddPhiOperand(&right, IR::Value{&c0_r});
        }
        merge.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&phi}, IR::Value{&sum_entry}});
        IR::Inst& out = merge.back();
        merge.AppendNewInst(IR::Opcode::Reference, {IR::Value{&out}});

        const std::array<std::vector<const IR::Block*>, 2> paths = {{
            {&entry, &left, &merge},
            {&entry, &right, &merge},
        }};
        const std::array<std::vector<const IR::Block*>, 2> prevs = {{
            {nullptr, &entry, &left},
            {nullptr, &entry, &right},
        }};

        std::array<std::vector<std::vector<EvalValue>>, 2> before;
        for (int p = 0; p < 2; ++p) {
            for (const EvalInputs& in : inputs) {
                before[p].push_back(EvaluateProgram(program, paths[p], prevs[p], in));
            }
        }

        RunOptPipeline(env, program);

        for (int p = 0; p < 2; ++p) {
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                const std::vector<EvalValue> after =
                    EvaluateProgram(program, paths[p], prevs[p], inputs[i]);
                Require(after.size() == before[p][i].size(), "phi output count mismatch");
                for (std::size_t j = 0; j < after.size(); ++j) {
                    Require(ValuesEqual(before[p][i][j], after[j]),
                            "shader_fuzz diamond phi mismatch");
                }
            }
        }
    }
}

void TargetedRegressionTests() {
    // 1. Dead CC flag pseudo-op must NOT block IAdd32 folding after DCE.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& x = b.back();
        b.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&x}, IR::Value{0U}});
        IR::Inst& add = b.back();
        b.AppendNewInst(IR::Opcode::GetCarryFromOp, {IR::Value{&add}}); // intentionally dead!
        b.AppendNewInst(IR::Opcode::GetOverflowFromOp, {IR::Value{&add}}); // intentionally dead!
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&add}});
        IR::Inst& ref = b.back();

        RunOptPipeline(env, prog);
        Require(ref.Arg(0).Resolve() == IR::Value{&x}, "dead CC flags blocked IAdd32(x, 0) -> x");
    }

    // 2. Predicate-via-SelectU32 collapse: INotEqual(SelectU32(cond, 1, 0), 0) -> cond.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& x = b.back();
        b.AppendNewInst(IR::Opcode::ULessThan, {IR::Value{&x}, IR::Value{42U}});
        IR::Inst& cond = b.back();
        b.AppendNewInst(IR::Opcode::SelectU32, {IR::Value{&cond}, IR::Value{1U}, IR::Value{0U}});
        IR::Inst& sel = b.back();
        b.AppendNewInst(IR::Opcode::INotEqual, {IR::Value{&sel}, IR::Value{0U}});
        IR::Inst& cmp = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&cmp}});
        IR::Inst& ref = b.back();

        RunOptPipeline(env, prog);
        Require(ref.Arg(0).Resolve() == IR::Value{&cond},
                "SelectU32 predicate roundtrip did not collapse to cond");
    }

    // 3. Dominator CSE eliminates duplicate GetCbufU32 + arithmetic + trivial Phi.
    {
        Shader::ObjectPool<IR::Inst> pool{64};
        IR::Block entry{pool}, left{pool}, right{pool}, merge{pool};
        entry.AddBranch(&left);
        entry.AddBranch(&right);
        left.AddBranch(&merge);
        right.AddBranch(&merge);
        IR::Program prog;
        prog.blocks = {&entry, &left, &right, &merge};
        prog.post_order_blocks = {&merge, &right, &left, &entry};
        DummyEnv env;

        entry.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{8U}});
        IR::Inst& c0 = entry.back();
        entry.AppendNewInst(IR::Opcode::IMul32, {IR::Value{&c0}, IR::Value{16U}});
        IR::Inst& mul_e = entry.back();
        entry.AppendNewInst(IR::Opcode::Reference, {IR::Value{&mul_e}});

        left.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{8U}});
        IR::Inst& c0_l = left.back();
        left.AppendNewInst(IR::Opcode::IMul32, {IR::Value{&c0_l}, IR::Value{16U}});
        IR::Inst& mul_l = left.back();

        right.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{8U}});
        IR::Inst& c0_r = right.back();
        right.AppendNewInst(IR::Opcode::IMul32, {IR::Value{16U}, IR::Value{&c0_r}});
        IR::Inst& mul_r = right.back();

        merge.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst& phi = merge.back();
        phi.SetFlags(IR::Type::U32);
        phi.AddPhiOperand(&left, IR::Value{&mul_l});
        phi.AddPhiOperand(&right, IR::Value{&mul_r});
        merge.AppendNewInst(IR::Opcode::Reference, {IR::Value{&phi}});

        RunOptPipeline(env, prog);
        Require(phi.Arg(0).Resolve() == IR::Value{&mul_e} &&
                    phi.Arg(1).Resolve() == IR::Value{&mul_e},
                "dominator CSE + commutative mul did not unify dominated branches");
    }

    // 4. IEEE-754 safety: FPMul32(inf, 0.0f) must NOT be mis-folded to 0.0f!
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetAttribute, {IR::Value{IR::Attribute::Generic0X}, IR::Value{0U}});
        IR::Inst& x = b.back();
        b.AppendNewInst(IR::Opcode::FPMul32, {IR::Value{&x}, IR::Value{0.0f}});
        IR::Inst& mul = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&mul}});
        IR::Inst& ref = b.back();

        RunOptPipeline(env, prog);
        Require(!ref.Arg(0).IsImmediate(), "FPMul32(x, 0.0f) must not fold for unknown x (inf*0=NaN)");
    }

    // 5. Upstream FoldISub32 non-commutativity regression: cbuf - (x + cbuf) == -x, NOT +x!
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& c0 = b.back();
        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{12U}});
        IR::Inst& x = b.back();
        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& c0_dup = b.back();
        b.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&x}, IR::Value{&c0_dup}});
        IR::Inst& sum = b.back();
        b.AppendNewInst(IR::Opcode::ISub32, {IR::Value{&c0}, IR::Value{&sum}});
        IR::Inst& sub = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&sub}});

        EvalInputs in;
        in.cbuf[0] = 100U;
        in.cbuf[3] = 7U;
        const std::vector<EvalValue> before = EvaluateProgram(prog, {&b}, {nullptr}, in);
        RunOptPipeline(env, prog);
        const std::vector<EvalValue> after = EvaluateProgram(prog, {&b}, {nullptr}, in);
        Require(before.size() == 1 && after.size() == 1 && ValuesEqual(before[0], after[0]),
                "FoldISub32 miscompiled cbuf - (x + cbuf)");
    }

    // 6. Interleaved trivial Phi between two non-trivial Phis must stay contiguous for PatchPhiNodes.
    {
        Shader::ObjectPool<IR::Inst> pool{64};
        IR::Block entry{pool}, left{pool}, right{pool}, merge{pool};
        entry.AddBranch(&left);
        entry.AddBranch(&right);
        left.AddBranch(&merge);
        right.AddBranch(&merge);
        IR::Program prog;
        prog.blocks = {&entry, &left, &right, &merge};
        prog.post_order_blocks = {&merge, &right, &left, &entry};
        DummyEnv env;

        entry.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& c0 = entry.back();
        left.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&c0}, IR::Value{1U}});
        IR::Inst& l1 = left.back();
        left.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&c0}, IR::Value{2U}});
        IR::Inst& l3 = left.back();
        right.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&c0}, IR::Value{3U}});
        IR::Inst& r1 = right.back();
        right.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&c0}, IR::Value{4U}});
        IR::Inst& r3 = right.back();

        merge.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst& phi1 = merge.back();
        phi1.SetFlags(IR::Type::U32);
        phi1.AddPhiOperand(&left, IR::Value{&l1});
        phi1.AddPhiOperand(&right, IR::Value{&r1});

        merge.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst& phi2_trivial = merge.back();
        phi2_trivial.SetFlags(IR::Type::U32);
        phi2_trivial.AddPhiOperand(&left, IR::Value{&c0});
        phi2_trivial.AddPhiOperand(&right, IR::Value{&c0});

        merge.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst& phi3 = merge.back();
        phi3.SetFlags(IR::Type::U32);
        phi3.AddPhiOperand(&left, IR::Value{&l3});
        phi3.AddPhiOperand(&right, IR::Value{&r3});

        merge.AppendNewInst(IR::Opcode::Reference, {IR::Value{&phi1}});
        merge.AppendNewInst(IR::Opcode::Reference, {IR::Value{&phi2_trivial}});
        IR::Inst& ref2 = merge.back();
        merge.AppendNewInst(IR::Opcode::Reference, {IR::Value{&phi3}});

        RunOptPipeline(env, prog);
        Require(phi1.GetOpcode() == IR::Opcode::Phi &&
                    phi2_trivial.GetOpcode() == IR::Opcode::Phi &&
                    phi3.GetOpcode() == IR::Opcode::Phi &&
                    ref2.Arg(0).Resolve() == IR::Value{&phi2_trivial},
                "SsaCsePass must preserve contiguous Phi nodes for SPIR-V PatchPhiNodes");
    }

    // 7. DemoteCombinationPass-style AbstractSyntaxNode::If holding LogicalOr(false, cond)
    // with DestructiveAddUsage(1) must NEVER be invalidated to Void.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block entry{pool}, body{pool}, merge{pool};
        entry.AddBranch(&body);
        entry.AddBranch(&merge);
        body.AddBranch(&merge);

        entry.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& x = entry.back();
        entry.AppendNewInst(IR::Opcode::IEqual, {IR::Value{&x}, IR::Value{0U}});
        IR::Inst& cmp = entry.back();
        entry.AppendNewInst(IR::Opcode::LogicalOr, {IR::Value{false}, IR::Value{&cmp}});
        IR::Inst& demote_cond = entry.back();
        demote_cond.DestructiveAddUsage(1);

        IR::Program prog;
        prog.blocks = {&entry, &body, &merge};
        prog.post_order_blocks = {&merge, &body, &entry};
        IR::AbstractSyntaxNode n0{};
        n0.type = IR::AbstractSyntaxNode::Type::Block;
        n0.data.block = &entry;
        IR::AbstractSyntaxNode n1{};
        n1.type = IR::AbstractSyntaxNode::Type::If;
        n1.data.if_node = {IR::U1{IR::Value{&demote_cond}}, &body, &merge};
        IR::AbstractSyntaxNode n2{};
        n2.type = IR::AbstractSyntaxNode::Type::Block;
        n2.data.block = &body;
        IR::AbstractSyntaxNode n3{};
        n3.type = IR::AbstractSyntaxNode::Type::EndIf;
        n3.data.end_if = {&merge};
        IR::AbstractSyntaxNode n4{};
        n4.type = IR::AbstractSyntaxNode::Type::Block;
        n4.data.block = &merge;
        prog.syntax_list = {n0, n1, n2, n3, n4};

        DummyEnv env;
        Opt::DeadCodeEliminationPass(prog);
        Opt::ConstantPropagationPass(env, prog);
        Opt::SsaCsePass(prog);
        Opt::ConstantPropagationPass(env, prog);
        Opt::SsaCsePass(prog);
        Opt::DeadCodeEliminationPass(prog);
        Require(prog.syntax_list[1].data.if_node.cond.Resolve() == IR::Value{&cmp},
                "DemoteCombinationPass syntax_list condition was invalidated");
    }

    // 8. ConvertF32F16(ConvertF16F32(x)) is lossy FP16 quantization and must NOT fold to x.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetAttribute, {IR::Value{IR::Attribute::Generic0X}, IR::Value{0U}});
        IR::Inst& x = b.back();
        b.AppendNewInst(IR::Opcode::ConvertF16F32, {IR::Value{&x}});
        IR::Inst& h = b.back();
        b.AppendNewInst(IR::Opcode::ConvertF32F16, {IR::Value{&h}});
        IR::Inst& back = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&back}});
        IR::Inst& ref = b.back();

        RunOptPipeline(env, prog);
        Require(ref.Arg(0).Resolve() == IR::Value{&back},
                "ConvertF32F16(ConvertF16F32(x)) must not fold away FP16 rounding");
    }

    // Signed zero, explicit flushing and directed rounding are visible in shader results.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;
        b.AppendNewInst(IR::Opcode::GetAttribute, {IR::Value{IR::Attribute::Generic0X}, IR::Value{0U}});
        IR::Inst& x = b.back();
        b.AppendNewInst(IR::Opcode::FPAdd32, {IR::Value{&x}, IR::Value{0.0f}});
        IR::Inst& add = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&add}});
        b.AppendNewInst(IR::Opcode::FPMul32, {IR::Value{0x1p-127f}, IR::Value{2.0f}});
        IR::Inst& mul = b.back();
        mul.SetFlags(IR::FpControl{.fmz_mode = IR::FmzMode::FTZ});
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&mul}});
        b.AppendNewInst(IR::Opcode::FPAdd32, {IR::Value{1.0f}, IR::Value{0x1p-24f}});
        IR::Inst& rounded = b.back();
        rounded.SetFlags(IR::FpControl{.rounding = IR::FpRounding::RP});
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&rounded}});
        RunOptPipeline(env, prog);
        Require(add.GetOpcode() == IR::Opcode::FPAdd32, "x + 0 must preserve signed zero");
        Require(mul.GetOpcode() == IR::Opcode::FPMul32, "FTZ must flush subnormal inputs");
        Require(rounded.GetOpcode() == IR::Opcode::FPAdd32, "directed rounding must survive");
    }

    // Sibling blocks cannot reuse one another's expressions.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block entry{pool}, left{pool}, right{pool};
        entry.AddBranch(&left);
        entry.AddBranch(&right);
        IR::Program prog;
        prog.post_order_blocks = {&right, &left, &entry};
        entry.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        for (IR::Block* block : {&left, &right}) {
            block->AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
            block->AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&block->back()}, IR::Value{1U}});
        }
        Opt::SsaCsePass(prog);
        for (IR::Block* block : {&left, &right}) {
            Require(block->back().GetOpcode() == IR::Opcode::IAdd32, "CSE escaped a sibling");
            Require(block->back().Arg(0).Resolve() == IR::Value{&entry.back()}, "missed dominator");
        }
    }

    // 9. FPMul32 with FmzMode::FTZ and 1.0f must not elide denorm flushing.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetAttribute, {IR::Value{IR::Attribute::Generic0X}, IR::Value{0U}});
        IR::Inst& x = b.back();
        b.AppendNewInst(IR::Opcode::FPMul32, {IR::Value{&x}, IR::Value{1.0f}});
        IR::Inst& mul = b.back();
        IR::FpControl ftz{};
        ftz.fmz_mode = IR::FmzMode::FTZ;
        mul.SetFlags(ftz);
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&mul}});
        IR::Inst& ref = b.back();

        RunOptPipeline(env, prog);
        Require(ref.Arg(0).Resolve() == IR::Value{&mul},
                "FPMul32.FTZ(x, 1.0f) must not be elided");
    }

    // 10. LogicalNot(IntCompare) must remain LogicalNot (not rewritten in-place to an inverted
    // comparison opcode, which triggers NVIDIA VK_ERROR_DEVICE_LOST on TOTK world-load shaders).
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& a = b.back();
        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{4U}});
        IR::Inst& c = b.back();
        b.AppendNewInst(IR::Opcode::SLessThan, {IR::Value{&a}, IR::Value{&c}});
        IR::Inst& cmp = b.back();
        b.AppendNewInst(IR::Opcode::LogicalNot, {IR::Value{&cmp}});
        IR::Inst& neg = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&neg}});
        IR::Inst& ref = b.back();

        RunOptPipeline(env, prog);
        Require(neg.GetOpcode() == IR::Opcode::LogicalNot &&
                    ref.Arg(0).Resolve() == IR::Value{&neg},
                "LogicalNot(SLessThan) must not be rewritten in-place");
    }

    // 11. Power-of-two XMAD multiply pattern must still collapse to IMul32(a, 16) so
    // bindless handle tracking (FindStridedIndex) and XMAD matchers continue to fire.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};
        DummyEnv env;

        b.AppendNewInst(IR::Opcode::GetCbufU32, {IR::Value{0U}, IR::Value{0U}});
        IR::Inst& a = b.back();
        b.AppendNewInst(IR::Opcode::BitFieldUExtract, {IR::Value{&a}, IR::Value{16U}, IR::Value{16U}});
        IR::Inst& hi = b.back();
        b.AppendNewInst(IR::Opcode::IMul32, {IR::Value{&hi}, IR::Value{16U}});
        IR::Inst& hi_mul = b.back();
        b.AppendNewInst(IR::Opcode::ShiftLeftLogical32, {IR::Value{&hi_mul}, IR::Value{16U}});
        IR::Inst& hi_shl = b.back();
        b.AppendNewInst(IR::Opcode::BitFieldUExtract, {IR::Value{&a}, IR::Value{0U}, IR::Value{16U}});
        IR::Inst& lo = b.back();
        b.AppendNewInst(IR::Opcode::IMul32, {IR::Value{&lo}, IR::Value{16U}});
        IR::Inst& lo_mul = b.back();
        b.AppendNewInst(IR::Opcode::IAdd32, {IR::Value{&hi_shl}, IR::Value{&lo_mul}});
        IR::Inst& xmad = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&xmad}});
        IR::Inst& ref = b.back();

        Opt::ConstantPropagationPass(env, prog);
        const IR::Value collapsed = ref.Arg(0).Resolve();
        IR::Inst* const collapsed_inst = collapsed.TryInstRecursive();
        Require(collapsed_inst != nullptr && collapsed_inst->GetOpcode() == IR::Opcode::IMul32 &&
                    collapsed_inst->Arg(0).Resolve() == IR::Value{&a} &&
                    collapsed_inst->Arg(1).Resolve().IsImmediate() &&
                    collapsed_inst->Arg(1).Resolve().U32() == 16U,
                "Power-of-two XMAD multiply failed to collapse to IMul32(a, 16)");
    }

    // 12. Geometry shader Layer reads around SetAttribute(Layer, ...) must NOT be CSE'd,
    // since SPIR-V aliases ctx.layer between input reads and output writes.
    {
        Shader::ObjectPool<IR::Inst> pool{32};
        IR::Block b{pool};
        IR::Program prog;
        prog.stage = Shader::Stage::Geometry;
        prog.blocks = {&b};
        prog.post_order_blocks = {&b};

        b.AppendNewInst(IR::Opcode::SetAttribute,
                        {IR::Value{IR::Attribute::Layer}, IR::Value{1.0f}, IR::Value{0U}});
        b.AppendNewInst(IR::Opcode::GetAttribute,
                        {IR::Value{IR::Attribute::Layer}, IR::Value{0U}});
        IR::Inst& read1 = b.back();
        b.AppendNewInst(IR::Opcode::SetAttribute,
                        {IR::Value{IR::Attribute::Layer}, IR::Value{2.0f}, IR::Value{0U}});
        b.AppendNewInst(IR::Opcode::GetAttribute,
                        {IR::Value{IR::Attribute::Layer}, IR::Value{0U}});
        IR::Inst& read2 = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&read1}});
        IR::Inst& ref1 = b.back();
        b.AppendNewInst(IR::Opcode::Reference, {IR::Value{&read2}});
        IR::Inst& ref2 = b.back();

        Opt::SsaCsePass(prog);
        Require(ref1.Arg(0).Resolve() == IR::Value{&read1} &&
                    ref2.Arg(0).Resolve() == IR::Value{&read2} &&
                    read2.GetOpcode() == IR::Opcode::GetAttribute,
                "SsaCsePass must not reuse Geometry Layer read across SetAttribute(Layer)");
    }
}

} // namespace

int main() {
    try {
        TargetedRegressionTests();
        FuzzSingleBlockPrograms(0x20261214ULL, 8000);
        FuzzDiamondPhiPrograms(0x20261215ULL, 1000);
        std::printf("shader_fuzz: 9000 randomized SSA programs + regressions verified (NaNs equivalent)\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "shader_fuzz EXCEPTION: %s\n", e.what());
        return 1;
    }
}
