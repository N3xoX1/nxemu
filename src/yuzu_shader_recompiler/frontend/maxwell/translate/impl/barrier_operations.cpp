// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include "common/bit_field.h"
#include <cstdint>
#include "yuzu_shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {
// Seems to be in CUDA terminology.
enum class LocalScope : uint64_t {
    CTA,
    GL,
    SYS,
    VC,
};
} // Anonymous namespace

void TranslatorVisitor::MEMBAR(uint64_t inst) {
    union {
        uint64_t raw;
        BitField<8, 2, LocalScope> scope;
    } const membar{inst};

    if (membar.scope == LocalScope::CTA) {
        ir.WorkgroupMemoryBarrier();
    } else {
        ir.DeviceMemoryBarrier();
    }
}

void TranslatorVisitor::DEPBAR() {
    // DEPBAR is a no-op
}

void TranslatorVisitor::BAR(uint64_t insn) {
    enum class Mode {
        RedPopc,
        Scan,
        RedAnd,
        RedOr,
        Sync,
        Arrive,
    };
    union {
        uint64_t raw;
        BitField<44, 1, uint64_t> is_b_imm;
        BitField<20, 8, IR::Reg> reg_b;
        BitField<20, 12, uint64_t> imm_b;
        BitField<42, 1, uint64_t> neg_pred;
        BitField<39, 3, IR::Pred> pred;
    } const bar{insn};

    const Mode mode{[insn] {
        switch (insn & 0x0000009B00000000ULL) {
        case 0x0000000200000000ULL:
            return Mode::RedPopc;
        case 0x0000000300000000ULL:
            return Mode::Scan;
        case 0x0000000A00000000ULL:
            return Mode::RedAnd;
        case 0x0000001200000000ULL:
            return Mode::RedOr;
        case 0x0000008000000000ULL:
            return Mode::Sync;
        case 0x0000008100000000ULL:
            return Mode::Arrive;
        }
        throw NotImplementedException("Invalid encoding");
    }()};
    if (mode != Mode::Sync) {
        throw NotImplementedException("BAR mode {}", mode);
    }
    // Input A is the index of one of 16 barriers. With ARV not supported, every thread has to reach
    // the same one, so the index makes no difference.
    // Input B is the number of threads the barrier waits for, zero for the whole workgroup. Vulkan
    // has no barrier for a part of it: waiting for threads that never arrive would hang the GPU.
    if (bar.is_b_imm == 0) {
        if (bar.reg_b != IR::Reg::RZ) {
            throw NotImplementedException("Non-immediate input B");
        }
    } else if (bar.imm_b != 0) {
        if (env.ShaderStage() != Stage::Compute) {
            throw NotImplementedException("Barrier thread count outside of compute");
        }
        const std::array<uint32_t, 3> size{env.WorkgroupSize()};
        if (bar.imm_b != uint64_t{size[0]} * size[1] * size[2]) {
            throw NotImplementedException("Barrier for a part of the workgroup");
        }
    }
    if (bar.pred != IR::Pred::PT && bar.neg_pred != 0) {
        throw NotImplementedException("Non-true input predicate");
    }
    ir.Barrier();
}

} // namespace Shader::Maxwell
