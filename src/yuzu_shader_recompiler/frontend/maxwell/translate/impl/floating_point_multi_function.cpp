// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
enum class Operation : uint64_t {
    Cos = 0,
    Sin = 1,
    Ex2 = 2,    // Base 2 exponent
    Lg2 = 3,    // Base 2 logarithm
    Rcp = 4,    // Reciprocal
    Rsq = 5,    // Reciprocal square root
    Rcp64H = 6, // 64-bit reciprocal
    Rsq64H = 7, // 64-bit reciprocal square root
    Sqrt = 8,
    Tanh = 9, // Only converted Switch 2 programs have it
};
} // Anonymous namespace

void TranslatorVisitor::MUFU(uint64_t insn) {
    // MUFU is used to implement a bunch of special functions. See Operation.
    union {
        uint64_t raw;
        BitField<0, 8, IR::Reg> dest_reg;
        BitField<8, 8, IR::Reg> src_reg;
        BitField<20, 4, Operation> operation;
        BitField<46, 1, uint64_t> abs;
        BitField<48, 1, uint64_t> neg;
        BitField<50, 1, uint64_t> sat;
    } const mufu{insn};

    const IR::F32 op_a{ir.FPAbsNeg(F(mufu.src_reg), mufu.abs != 0, mufu.neg != 0)};
    IR::F32 value{[&]() -> IR::F32 {
        switch (mufu.operation) {
        case Operation::Cos:
            return ir.FPCos(op_a);
        case Operation::Sin:
            return ir.FPSin(op_a);
        case Operation::Ex2:
            return ir.FPExp2(op_a);
        case Operation::Lg2:
            return ir.FPLog2(op_a);
        case Operation::Rcp:
            return ir.FPRecip(op_a);
        case Operation::Rsq:
            return ir.FPRecipSqrt(op_a);
        case Operation::Rcp64H:
            throw NotImplementedException("MUFU.RCP64H");
        case Operation::Rsq64H:
            throw NotImplementedException("MUFU.RSQ64H");
        case Operation::Sqrt:
            return ir.FPSqrt(op_a);
        case Operation::Tanh: {
            if (!env.IsNativeProgram()) {
                throw NotImplementedException("MUFU.TANH");
            }
            // The result rounds to one long before the limits, where the exponent would overflow
            const IR::F32 limited{ir.FPClamp(op_a, ir.Imm32(-16.0f), ir.Imm32(16.0f))};
            const IR::F32 power{ir.FPExp2(ir.FPMul(limited, ir.Imm32(2.0f * 1.44269504f)))};
            return ir.FPMul(ir.FPAdd(power, ir.Imm32(-1.0f)),
                            ir.FPRecip(ir.FPAdd(power, ir.Imm32(1.0f))));
        }
        default:
            throw NotImplementedException("Invalid MUFU operation {}", mufu.operation.Value());
        }
    }()};

    if (mufu.sat) {
        value = ir.FPSaturate(value);
    }

    F(mufu.dest_reg, value);
}

} // namespace Shader::Maxwell
