// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include <oaknut/code_block.hpp>
#include <oaknut/oaknut.hpp>

#include "common/alignment.h"
#include "common/bit_field.h"
#include "common/scope_exit.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/macro/macro_jit_arm64.h"

#include "yuzu_video_core/macro/macro_jit_state.h"

namespace Tegra {
namespace {
using Macro::JITState;
using Macro::ProgramType;
using namespace oaknut::util;

// All persistent state lives in AAPCS64 callee-saved registers (X19-X28), so C++
// helper calls (Send) require zero register spills.
constexpr oaknut::XReg STATE = X19;
constexpr oaknut::WReg RESULT = W20;
constexpr oaknut::XReg PARAMETER_INDEX = X21;
constexpr oaknut::XReg PARAMETER_COUNT = X22;
constexpr oaknut::WReg METHOD_ADDRESS = W23;
constexpr oaknut::XReg BRANCH_HOLDER = X24;
constexpr oaknut::WReg CARRY_FLAG = W25;
constexpr oaknut::XReg MAXWELL3D = X26;
constexpr oaknut::XReg SEND_FN = X27;
constexpr oaknut::XReg FRONT_REGS = X28;

// Minimum 64 KiB (multiple of macOS 16 KiB pages), scaling up for large macros.
constexpr size_t MIN_CODE_SIZE = 0x10000;
constexpr size_t CODE_PAGE_ALIGN = 0x4000;

size_t EstimateCodeSize(size_t num_ops) {
    return (std::max)(MIN_CODE_SIZE,
                      Common::AlignUp<size_t>(num_ops * 128 + 0x1000, CODE_PAGE_ALIGN));
}

class MacroJITArm64Impl final : public CachedMacro {
public:
    explicit MacroJITArm64Impl(Engines::Maxwell3D& maxwell3d_, const std::vector<uint32_t>& code_)
        : code_block_size{EstimateCodeSize(code_.size())}, mem{code_block_size}, gen{mem.ptr()},
          labels(code_.size() + 1), delay_skip(code_.size()), code{code_},
          maxwell3d{maxwell3d_} {
        Compile();
    }

    void Execute(const std::vector<uint32_t>& parameters, uint32_t method) override;

private:
    void Optimizer_ScanFlags();

    void Compile();
    bool Compile_NextInstruction();

    void Compile_ALU(Macro::Opcode opcode);
    void Compile_AddImmediate(Macro::Opcode opcode);
    void Compile_ExtractInsert(Macro::Opcode opcode);
    void Compile_ExtractShiftLeftImmediate(Macro::Opcode opcode);
    void Compile_ExtractShiftLeftRegister(Macro::Opcode opcode);
    void Compile_Read(Macro::Opcode opcode);
    void Compile_Branch(Macro::Opcode opcode);

    oaknut::WReg Compile_FetchParameter();
    oaknut::WReg Compile_GetRegister(uint32_t index, oaknut::WReg dst);
    void Compile_AddImm32(oaknut::WReg dst, int32_t imm);

    void Compile_ProcessResult(Macro::ResultOperation operation, uint32_t reg);
    void Compile_Send(oaknut::WReg value);

    Macro::Opcode GetOpCode() const;

    struct OptimizerState {
        bool can_skip_carry{};
        bool has_delayed_pc{};
        bool zero_reg_skip{};
        bool skip_dummy_addimmediate{};
        bool optimize_for_method_move{};
    };
    OptimizerState optimizer{};

    size_t code_block_size{};
    oaknut::CodeBlock mem;
    oaknut::CodeGenerator gen;

    std::optional<Macro::Opcode> next_opcode{};
    ProgramType program{nullptr};

    std::vector<oaknut::Label> labels;
    std::vector<oaknut::Label> delay_skip;
    oaknut::Label end_of_code{};

    bool is_delay_slot{};
    uint32_t pc{};

    const std::vector<uint32_t>& code;
    Engines::Maxwell3D& maxwell3d;
};

void MacroJITArm64Impl::Execute(const std::vector<uint32_t>& parameters,
                                [[maybe_unused]] uint32_t method) {
    ASSERT_OR_EXECUTE(program != nullptr, { return; });
    Macro::RunProgram(program, maxwell3d, parameters);
}

void MacroJITArm64Impl::Compile_AddImm32(oaknut::WReg dst, int32_t imm) {
    if (imm > 0) {
        const uint32_t uimm = static_cast<uint32_t>(imm);
        if (oaknut::AddSubImm::is_valid(uimm)) {
            gen.ADD(dst, dst, uimm);
        } else {
            gen.MOV(W9, uimm);
            gen.ADD(dst, dst, W9);
        }
    } else if (imm < 0) {
        const uint32_t neg = static_cast<uint32_t>(-static_cast<int64_t>(imm));
        if (oaknut::AddSubImm::is_valid(neg)) {
            gen.SUB(dst, dst, neg);
        } else {
            gen.MOV(W9, neg);
            gen.SUB(dst, dst, W9);
        }
    }
}

void MacroJITArm64Impl::Compile_ALU(Macro::Opcode opcode) {
    const bool is_move = optimizer.zero_reg_skip && opcode.src_a != 0 && opcode.src_b == 0;
    const bool skip_operation =
        is_move &&
        (opcode.alu_operation == Macro::ALUOperation::Xor ||
         opcode.alu_operation == Macro::ALUOperation::Or ||
         (optimizer.can_skip_carry &&
          (opcode.alu_operation == Macro::ALUOperation::Add ||
           opcode.alu_operation == Macro::ALUOperation::Subtract)));

    const oaknut::WReg src_a = Compile_GetRegister(opcode.src_a, RESULT);
    const oaknut::WReg src_b = W9;
    if (!skip_operation) {
        Compile_GetRegister(opcode.src_b, src_b);
    }

    switch (opcode.alu_operation) {
    case Macro::ALUOperation::Add:
        if (!skip_operation) {
            if (optimizer.can_skip_carry) {
                gen.ADD(src_a, src_a, src_b);
            } else {
                gen.ADDS(src_a, src_a, src_b);
                gen.CSET(CARRY_FLAG, oaknut::Cond::CS);
            }
        } else if (!optimizer.can_skip_carry) {
            gen.MOV(CARRY_FLAG, WZR);
        }
        break;
    case Macro::ALUOperation::AddWithCarry:
        // CARRY_FLAG is strictly 0 or 1; CMP(CARRY_FLAG, 1) sets host C = CARRY_FLAG.
        gen.CMP(CARRY_FLAG, 1);
        gen.ADCS(src_a, src_a, src_b);
        gen.CSET(CARRY_FLAG, oaknut::Cond::CS);
        break;
    case Macro::ALUOperation::Subtract:
        if (!skip_operation) {
            if (optimizer.can_skip_carry) {
                gen.SUB(src_a, src_a, src_b);
            } else {
                // ARM64 SUBS sets C=1 when no borrow occurred, matching Maxwell carry natively.
                gen.SUBS(src_a, src_a, src_b);
                gen.CSET(CARRY_FLAG, oaknut::Cond::CS);
            }
        } else if (!optimizer.can_skip_carry) {
            gen.MOV(CARRY_FLAG, 1);
        }
        break;
    case Macro::ALUOperation::SubtractWithBorrow:
        // SBCS computes src_a - src_b - (1 - C) and sets C = !borrow_out.
        gen.CMP(CARRY_FLAG, 1);
        gen.SBCS(src_a, src_a, src_b);
        gen.CSET(CARRY_FLAG, oaknut::Cond::CS);
        break;
    case Macro::ALUOperation::Xor:
        if (!skip_operation) {
            gen.EOR(src_a, src_a, src_b);
        }
        break;
    case Macro::ALUOperation::Or:
        if (!skip_operation) {
            gen.ORR(src_a, src_a, src_b);
        }
        break;
    case Macro::ALUOperation::And:
        gen.AND(src_a, src_a, src_b);
        break;
    case Macro::ALUOperation::AndNot:
        gen.BIC(src_a, src_a, src_b);
        break;
    case Macro::ALUOperation::Nand:
        gen.AND(src_a, src_a, src_b);
        gen.MVN(src_a, src_a);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented ALU operation {}", opcode.alu_operation.Value());
        break;
    }
    Compile_ProcessResult(opcode.result_operation, opcode.dst);
}

void MacroJITArm64Impl::Compile_AddImmediate(Macro::Opcode opcode) {
    if (optimizer.skip_dummy_addimmediate) {
        if (opcode.result_operation == Macro::ResultOperation::Move && opcode.dst == 0) {
            return;
        }
    }
    if (optimizer.optimize_for_method_move &&
        opcode.result_operation == Macro::ResultOperation::MoveAndSetMethod) {
        if (next_opcode.has_value()) {
            const Macro::Opcode next = *next_opcode;
            const Macro::Opcode previous{pc > 0 ? code[pc - 1] : 0};
            const bool in_delay_slot =
                pc > 0 &&
                ((previous.operation == Macro::Operation::Branch && !previous.branch_annul) ||
                 previous.is_exit);
            const bool next_reads_dst =
                opcode.dst != 0 && (next.src_a == opcode.dst || next.src_b == opcode.dst);
            if (!opcode.is_exit && !in_delay_slot && !next_reads_dst &&
                next.operation != Macro::Operation::Branch &&
                next.result_operation == Macro::ResultOperation::MoveAndSetMethod &&
                opcode.dst == next.dst) {
                return;
            }
        }
    }
    if (optimizer.zero_reg_skip && opcode.src_a == 0) {
        if (opcode.immediate == 0) {
            gen.MOV(RESULT, WZR);
        } else {
            gen.MOV(RESULT, static_cast<uint32_t>(opcode.immediate.Value()));
        }
    } else {
        const oaknut::WReg result = Compile_GetRegister(opcode.src_a, RESULT);
        Compile_AddImm32(result, opcode.immediate.Value());
    }
    Compile_ProcessResult(opcode.result_operation, opcode.dst);
}

void MacroJITArm64Impl::Compile_ExtractInsert(Macro::Opcode opcode) {
    const oaknut::WReg dst = Compile_GetRegister(opcode.src_a, RESULT);
    const uint32_t bf_size = opcode.bf_size;
    if (bf_size != 0) {
        const oaknut::WReg src = Compile_GetRegister(opcode.src_b, W9);
        const uint32_t src_bit = opcode.bf_src_bit;
        const uint32_t dst_bit = opcode.bf_dst_bit;
        const uint32_t clamped_width = (std::min)(bf_size, 32U - dst_bit);
        if (src_bit == 0) {
            gen.BFI(dst, src, dst_bit, clamped_width);
        } else if (dst_bit == 0 && src_bit + bf_size <= 32U) {
            gen.BFXIL(dst, src, src_bit, bf_size);
        } else {
            gen.LSR(src, src, src_bit);
            gen.BFI(dst, src, dst_bit, clamped_width);
        }
    }
    Compile_ProcessResult(opcode.result_operation, opcode.dst);
}

void MacroJITArm64Impl::Compile_ExtractShiftLeftImmediate(Macro::Opcode opcode) {
    const oaknut::WReg shift = Compile_GetRegister(opcode.src_a, W9);
    const oaknut::WReg src = Compile_GetRegister(opcode.src_b, RESULT);
    const uint32_t bf_mask = opcode.GetBitfieldMask();

    if (bf_mask == 0) {
        gen.MOV(src, WZR);
    } else {
        gen.LSR(src, src, shift);
        gen.AND(src, src, bf_mask);
        if (opcode.bf_dst_bit != 0) {
            gen.LSL(src, src, opcode.bf_dst_bit.Value());
        }
    }
    Compile_ProcessResult(opcode.result_operation, opcode.dst);
}

void MacroJITArm64Impl::Compile_ExtractShiftLeftRegister(Macro::Opcode opcode) {
    const oaknut::WReg shift = Compile_GetRegister(opcode.src_a, W9);
    const oaknut::WReg src = Compile_GetRegister(opcode.src_b, RESULT);
    const uint32_t bf_mask = opcode.GetBitfieldMask();

    if (bf_mask == 0) {
        gen.MOV(src, WZR);
    } else {
        if (opcode.bf_src_bit != 0) {
            gen.LSR(src, src, opcode.bf_src_bit.Value());
        }
        gen.AND(src, src, bf_mask);
        gen.LSL(src, src, shift);
    }
    Compile_ProcessResult(opcode.result_operation, opcode.dst);
}

void MacroJITArm64Impl::Compile_Read(Macro::Opcode opcode) {
    if (optimizer.zero_reg_skip && opcode.src_a == 0) {
        if (opcode.immediate == 0) {
            gen.MOV(RESULT, WZR);
        } else {
            gen.MOV(RESULT, static_cast<uint32_t>(opcode.immediate.Value()));
        }
    } else {
        const oaknut::WReg result = Compile_GetRegister(opcode.src_a, RESULT);
        Compile_AddImm32(result, opcode.immediate.Value());
    }

    oaknut::Label done;
    gen.CMP(RESULT, static_cast<uint32_t>(Engines::Maxwell3D::Regs::NUM_REGS));
    gen.CSEL(RESULT, RESULT, WZR, oaknut::Cond::LO);
    gen.B(oaknut::Cond::HS, done);
    gen.LDR(RESULT, FRONT_REGS, oaknut::RReg{RESULT}, oaknut::IndexExt::UXTW, 2);
    gen.l(done);
    Compile_ProcessResult(opcode.result_operation, opcode.dst);
}

void MacroJITArm64Impl::Compile_Send(oaknut::WReg value) {
    // Move value into W2 first so value == W0 or W1 is never clobbered.
    gen.MOV(W2, value);
    gen.MOV(W1, METHOD_ADDRESS);
    gen.MOV(X0, STATE);
    gen.BLR(SEND_FN);

    oaknut::Label dont_process;
    // Extract increment bits [17:12]; if zero, method address doesn't update.
    gen.UBFX(W9, METHOD_ADDRESS, 12, 6);
    gen.CBZ(W9, dont_process);
    gen.ADD(W10, METHOD_ADDRESS, W9);
    gen.AND(W10, W10, 0xFFFU);
    gen.ORR(METHOD_ADDRESS, W10, W9, oaknut::LogShift::LSL, 12);
    gen.l(dont_process);
}

void MacroJITArm64Impl::Compile_Branch(Macro::Opcode opcode) {
    ASSERT_MSG(!is_delay_slot, "Executing a branch in a delay slot is not valid");
    const int64_t target =
        static_cast<int64_t>(pc) + static_cast<int64_t>(opcode.immediate.Value());
    const size_t jump_address =
        target >= 0 && static_cast<uint64_t>(target) < code.size() ? static_cast<size_t>(target)
                                                                   : code.size();

    oaknut::Label end;
    const oaknut::WReg value = Compile_GetRegister(opcode.src_a, W9);
    if (optimizer.has_delayed_pc) {
        switch (opcode.branch_condition) {
        case Macro::BranchCondition::Zero:
            gen.CBNZ(value, end);
            break;
        case Macro::BranchCondition::NotZero:
            gen.CBZ(value, end);
            break;
        }

        if (opcode.branch_annul) {
            gen.MOV(BRANCH_HOLDER, XZR);
            gen.B(labels[jump_address]);
        } else {
            oaknut::Label handle_post_exit;
            oaknut::Label skip;
            gen.B(skip);

            gen.l(handle_post_exit);
            gen.MOV(BRANCH_HOLDER, XZR);
            gen.B(labels[jump_address]);

            gen.l(skip);
            gen.ADR(BRANCH_HOLDER, handle_post_exit);
            gen.B(delay_skip[pc]);
        }
    } else {
        switch (opcode.branch_condition) {
        case Macro::BranchCondition::Zero:
            gen.CBZ(value, labels[jump_address]);
            break;
        case Macro::BranchCondition::NotZero:
            gen.CBNZ(value, labels[jump_address]);
            break;
        }
    }

    gen.l(end);
}

void MacroJITArm64Impl::Optimizer_ScanFlags() {
    optimizer.can_skip_carry = true;
    optimizer.has_delayed_pc = false;
    for (const uint32_t raw_op : code) {
        Macro::Opcode op{};
        op.raw = raw_op;

        if (op.operation == Macro::Operation::ALU) {
            if (op.alu_operation == Macro::ALUOperation::AddWithCarry ||
                op.alu_operation == Macro::ALUOperation::SubtractWithBorrow) {
                optimizer.can_skip_carry = false;
            }
        }

        if (op.operation == Macro::Operation::Branch) {
            if (!op.branch_annul) {
                optimizer.has_delayed_pc = true;
            }
        }
    }
}

void MacroJITArm64Impl::Compile() {
    mem.unprotect();
    SCOPE_EXIT {
        mem.protect();
    };

    // Save FP/LR and all callee-saved registers X19-X28 (96 bytes, 16-byte aligned).
    gen.STP(X29, X30, SP, PRE_INDEXED, -96);
    gen.MOV(X29, SP);
    gen.STP(X19, X20, SP, 16);
    gen.STP(X21, X22, SP, 32);
    gen.STP(X23, X24, SP, 48);
    gen.STP(X25, X26, SP, 64);
    gen.STP(X27, X28, SP, 80);

    gen.MOV(STATE, X0);
    gen.MOV(PARAMETER_INDEX, 1);
    gen.MOV(PARAMETER_COUNT, X1);
    gen.MOV(RESULT, WZR);
    gen.MOV(METHOD_ADDRESS, WZR);
    gen.MOV(BRANCH_HOLDER, XZR);
    gen.MOV(CARRY_FLAG, WZR);
    gen.LDR(MAXWELL3D, STATE, 0);
    gen.MOV(SEND_FN, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&JITState::Send)));
    constexpr uint64_t front_regs_offset =
        offsetof(Engines::Maxwell3D, front_regs) + offsetof(Engines::Maxwell3D::Regs, reg_array);
    gen.MOV(X9, front_regs_offset);
    gen.ADD(FRONT_REGS, MAXWELL3D, X9);

    optimizer.zero_reg_skip = true;
    optimizer.skip_dummy_addimmediate = true;
    optimizer.optimize_for_method_move = true;

    Optimizer_ScanFlags();

    const uint32_t op_count = static_cast<uint32_t>(code.size());
    for (uint32_t i = 0; i < op_count; ++i) {
        if (i < op_count - 1) {
            pc = i + 1;
            next_opcode = GetOpCode();
        } else {
            next_opcode = {};
        }
        pc = i;
        Compile_NextInstruction();
    }

    gen.l(labels[code.size()]);
    gen.l(end_of_code);

    gen.LDP(X27, X28, SP, 80);
    gen.LDP(X25, X26, SP, 64);
    gen.LDP(X23, X24, SP, 48);
    gen.LDP(X21, X22, SP, 32);
    gen.LDP(X19, X20, SP, 16);
    gen.LDP(X29, X30, SP, POST_INDEXED, 96);
    gen.RET();

    const size_t emitted_bytes = static_cast<size_t>(gen.offset());
    ASSERT(emitted_bytes <= code_block_size);
    mem.invalidate(mem.ptr(), emitted_bytes);
    program = reinterpret_cast<ProgramType>(mem.ptr());
}

bool MacroJITArm64Impl::Compile_NextInstruction() {
    const Macro::Opcode opcode = GetOpCode();
    gen.l(labels[pc]);

    switch (opcode.operation) {
    case Macro::Operation::ALU:
        Compile_ALU(opcode);
        break;
    case Macro::Operation::AddImmediate:
        Compile_AddImmediate(opcode);
        break;
    case Macro::Operation::ExtractInsert:
        Compile_ExtractInsert(opcode);
        break;
    case Macro::Operation::ExtractShiftLeftImmediate:
        Compile_ExtractShiftLeftImmediate(opcode);
        break;
    case Macro::Operation::ExtractShiftLeftRegister:
        Compile_ExtractShiftLeftRegister(opcode);
        break;
    case Macro::Operation::Read:
        Compile_Read(opcode);
        break;
    case Macro::Operation::Branch:
        Compile_Branch(opcode);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented opcode {}", opcode.operation.Value());
        break;
    }

    if (optimizer.has_delayed_pc) {
        oaknut::Label no_delay_slot;
        gen.CBZ(BRANCH_HOLDER, no_delay_slot);
        gen.MOV(X9, BRANCH_HOLDER);
        gen.MOV(BRANCH_HOLDER, XZR);
        gen.BR(X9);
        gen.l(no_delay_slot);
        if (opcode.is_exit) {
            gen.ADR(BRANCH_HOLDER, end_of_code);
        }
        gen.l(delay_skip[pc]);
        if (opcode.is_exit) {
            return false;
        }
    } else {
        gen.CBNZ(BRANCH_HOLDER, end_of_code);
        if (opcode.is_exit) {
            gen.MOV(BRANCH_HOLDER, uint64_t{1});
            return false;
        }
    }
    return true;
}

oaknut::WReg MacroJITArm64Impl::Compile_FetchParameter() {
    oaknut::Label done;
    gen.MOV(W0, WZR);
    gen.CMP(PARAMETER_INDEX, PARAMETER_COUNT);
    gen.B(oaknut::Cond::HS, done);
    gen.LDR(X9, STATE, offsetof(JITState, parameters));
    gen.LDR(W0, X9, oaknut::RReg{PARAMETER_INDEX}, oaknut::IndexExt::LSL, 2);
    gen.ADD(PARAMETER_INDEX, PARAMETER_INDEX, 1);
    gen.l(done);
    return W0;
}

oaknut::WReg MacroJITArm64Impl::Compile_GetRegister(uint32_t index, oaknut::WReg dst) {
    if (index == 0) {
        gen.MOV(dst, WZR);
    } else {
        gen.LDR(dst, STATE, offsetof(JITState, registers) + index * sizeof(uint32_t));
    }
    return dst;
}

void MacroJITArm64Impl::Compile_ProcessResult(Macro::ResultOperation operation, uint32_t reg) {
    const auto SetRegister = [this](uint32_t reg_index, const oaknut::WReg& result) {
        if (reg_index == 0) {
            return;
        }
        gen.STR(result, STATE, offsetof(JITState, registers) + reg_index * sizeof(uint32_t));
    };
    const auto SetMethodAddress = [this](const oaknut::WReg& reg32) {
        gen.MOV(METHOD_ADDRESS, reg32);
    };

    switch (operation) {
    case Macro::ResultOperation::IgnoreAndFetch:
        SetRegister(reg, Compile_FetchParameter());
        break;
    case Macro::ResultOperation::Move:
        SetRegister(reg, RESULT);
        break;
    case Macro::ResultOperation::MoveAndSetMethod:
        SetRegister(reg, RESULT);
        SetMethodAddress(RESULT);
        break;
    case Macro::ResultOperation::FetchAndSend:
        SetRegister(reg, Compile_FetchParameter());
        Compile_Send(RESULT);
        break;
    case Macro::ResultOperation::MoveAndSend:
        SetRegister(reg, RESULT);
        Compile_Send(RESULT);
        break;
    case Macro::ResultOperation::FetchAndSetMethod:
        SetRegister(reg, Compile_FetchParameter());
        SetMethodAddress(RESULT);
        break;
    case Macro::ResultOperation::MoveAndSetMethodFetchAndSend:
        SetRegister(reg, RESULT);
        SetMethodAddress(RESULT);
        Compile_Send(Compile_FetchParameter());
        break;
    case Macro::ResultOperation::MoveAndSetMethodSend:
        SetRegister(reg, RESULT);
        SetMethodAddress(RESULT);
        gen.UBFX(RESULT, RESULT, 12, 6);
        Compile_Send(RESULT);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented macro operation {}", operation);
        break;
    }
}

Macro::Opcode MacroJITArm64Impl::GetOpCode() const {
    ASSERT(pc < code.size());
    return {code[pc]};
}

} // Anonymous namespace

MacroJITArm64::MacroJITArm64(Engines::Maxwell3D& maxwell3d_)
    : MacroEngine{maxwell3d_}, maxwell3d{maxwell3d_} {}

std::unique_ptr<CachedMacro> MacroJITArm64::Compile(const std::vector<uint32_t>& code) {
    return std::make_unique<MacroJITArm64Impl>(maxwell3d, code);
}

} // namespace Tegra
