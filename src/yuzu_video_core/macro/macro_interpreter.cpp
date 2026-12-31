// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <optional>

#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/macro/macro_interpreter.h"

namespace Tegra {
namespace {
class MacroInterpreterImpl final : public CachedMacro {
public:
    explicit MacroInterpreterImpl(Engines::Maxwell3D& maxwell3d_, const std::vector<uint32_t>& code_)
        : maxwell3d{maxwell3d_}, code{code_}, code_data{code_.data()},
          code_bytes{static_cast<uint32_t>(code_.size() * sizeof(uint32_t))} {}

    void Execute(const std::vector<uint32_t>& params, uint32_t method) override;

private:
    /// Resets the execution engine state, zeroing registers, etc.
    void Reset();

    /**
     * Executes a single macro instruction located at the current program counter. Returns whether
     * the interpreter should keep running.
     *
     * @param is_delay_slot Whether the current step is being executed due to a delay slot in a
     *                      previous instruction.
     */
    bool Step(bool is_delay_slot);

    /// Calculates the result of an ALU operation. src_a OP src_b;
    uint32_t GetALUResult(Macro::ALUOperation operation, uint32_t src_a, uint32_t src_b);

    /// Performs the result operation on the input result and stores it in the specified register
    /// (if necessary).
    void ProcessResult(Macro::ResultOperation operation, uint32_t reg, uint32_t result);

    /// Evaluates the branch condition and returns whether the branch should be taken or not.
    bool EvaluateBranchCondition(Macro::BranchCondition cond, uint32_t value) const;

    /// Reads an opcode at the current program counter location.
    Macro::Opcode GetOpcode() const;

    /// Returns the specified register's value. Register 0 is hardcoded to always return 0.
    uint32_t GetRegister(uint32_t register_id) const;

    /// Sets the register to the input value.
    void SetRegister(uint32_t register_id, uint32_t value);

    /// Sets the method address to use for the next Send instruction.
    void SetMethodAddress(uint32_t address);

    /// Calls a GPU Engine method with the input parameter.
    void Send(uint32_t value);

    /// Reads a GPU register located at the method address.
    uint32_t Read(uint32_t method) const;

    /// Returns the next parameter in the parameter queue.
    uint32_t FetchParameter();

    Engines::Maxwell3D& maxwell3d;

    /// Current program counter
    uint32_t pc{};
    /// Program counter to execute at after the delay slot is executed.
    std::optional<uint32_t> delayed_pc;

    /// General purpose macro registers.
    std::array<uint32_t, Macro::NUM_MACRO_REGISTERS> registers = {};

    /// Method address to use for the next Send instruction.
    Macro::MethodAddress method_address = {};

    /// The caller owns the parameters throughout Execute. A snapshot is only needed if the macro
    /// itself invokes another macro, which may mutate the caller's parameter vector.
    const uint32_t* parameters = nullptr;
    std::vector<uint32_t> stable_parameters;
    bool parameters_snapshotted = false;
    std::size_t num_parameters = 0;
    /// Index of the next parameter that will be fetched by the 'parm' instruction.
    uint32_t next_parameter_index = 0;

    bool carry_flag = false;
    const std::vector<uint32_t>& code;
    const uint32_t* code_data{};
    uint32_t code_bytes{};
};

void MacroInterpreterImpl::Execute(const std::vector<uint32_t>& params, uint32_t method) {
    Reset();

    if (params.empty()) [[unlikely]] {
        ASSERT_MSG(false, "MME macro received an empty parameter FIFO");
        return;
    }
    registers[1] = params[0];
    num_parameters = params.size();
    parameters = params.data();

    // Execute the code until we hit an exit condition.
    bool keep_executing = true;
    while (keep_executing) {
        keep_executing = Step(false);
    }

    // Assert the the macro used all the input parameters
    if (next_parameter_index != num_parameters) [[unlikely]] {
        ASSERT_MSG(false, "MME macro did not consume its parameter FIFO");
    }
}

void MacroInterpreterImpl::Reset() {
    registers = {};
    pc = 0;
    delayed_pc = {};
    method_address.raw = 0;
    parameters = nullptr;
    parameters_snapshotted = false;
    num_parameters = 0;
    // The next parameter index starts at 1, because $r1 already has the value of the first
    // parameter.
    next_parameter_index = 1;
    carry_flag = false;
}

bool MacroInterpreterImpl::Step(bool is_delay_slot) {
    uint32_t base_address = pc;

    Macro::Opcode opcode = GetOpcode();
    pc += 4;

    // Update the program counter if we were delayed
    if (delayed_pc) {
        ASSERT(is_delay_slot);
        pc = *delayed_pc;
        delayed_pc = {};
    }

    switch (opcode.operation) {
    case Macro::Operation::ALU: {
        uint32_t result = GetALUResult(opcode.alu_operation, GetRegister(opcode.src_a),
                                  GetRegister(opcode.src_b));
        ProcessResult(opcode.result_operation, opcode.dst, result);
        break;
    }
    case Macro::Operation::AddImmediate: {
        ProcessResult(opcode.result_operation, opcode.dst,
                      GetRegister(opcode.src_a) + opcode.immediate);
        break;
    }
    case Macro::Operation::ExtractInsert: {
        uint32_t dst = GetRegister(opcode.src_a);
        uint32_t src = GetRegister(opcode.src_b);

        src = (src >> opcode.bf_src_bit) & opcode.GetBitfieldMask();
        dst &= ~(opcode.GetBitfieldMask() << opcode.bf_dst_bit);
        dst |= src << opcode.bf_dst_bit;
        ProcessResult(opcode.result_operation, opcode.dst, dst);
        break;
    }
    case Macro::Operation::ExtractShiftLeftImmediate: {
        // Maxwell's variable shifts follow the x86 macro JIT's 5-bit shift-count semantics.
        uint32_t dst = Macro::MaskShiftCount(GetRegister(opcode.src_a));
        uint32_t src = GetRegister(opcode.src_b);

        uint32_t result = ((src >> dst) & opcode.GetBitfieldMask()) << opcode.bf_dst_bit;

        ProcessResult(opcode.result_operation, opcode.dst, result);
        break;
    }
    case Macro::Operation::ExtractShiftLeftRegister: {
        uint32_t dst = Macro::MaskShiftCount(GetRegister(opcode.src_a));
        uint32_t src = GetRegister(opcode.src_b);

        uint32_t result = ((src >> opcode.bf_src_bit) & opcode.GetBitfieldMask()) << dst;

        ProcessResult(opcode.result_operation, opcode.dst, result);
        break;
    }
    case Macro::Operation::Read: {
        uint32_t result = Read(GetRegister(opcode.src_a) + opcode.immediate);
        ProcessResult(opcode.result_operation, opcode.dst, result);
        break;
    }
    case Macro::Operation::Branch: {
        ASSERT_MSG(!is_delay_slot, "Executing a branch in a delay slot is not valid");
        uint32_t value = GetRegister(opcode.src_a);
        bool taken = EvaluateBranchCondition(opcode.branch_condition, value);
        if (taken) {
            // Ignore the delay slot if the branch has the annul bit.
            if (opcode.branch_annul) {
                pc = base_address + opcode.GetBranchTarget();
                return true;
            }

            delayed_pc = base_address + opcode.GetBranchTarget();
            // Execute one more instruction due to the delay slot.
            return Step(true);
        }
        break;
    }
    default:
        UNIMPLEMENTED_MSG("Unimplemented macro operation {}", opcode.operation.Value());
        break;
    }

    // An instruction with the Exit flag will not actually
    // cause an exit if it's executed inside a delay slot.
    if (opcode.is_exit && !is_delay_slot) {
        // Exit has a delay slot, execute the next instruction
        Step(true);
        return false;
    }

    return true;
}

uint32_t MacroInterpreterImpl::GetALUResult(Macro::ALUOperation operation, uint32_t src_a, uint32_t src_b) {
    switch (operation) {
    case Macro::ALUOperation::Add: {
        const uint64_t result{static_cast<uint64_t>(src_a) + src_b};
        carry_flag = result > 0xffffffff;
        return static_cast<uint32_t>(result);
    }
    case Macro::ALUOperation::AddWithCarry: {
        const uint64_t result{static_cast<uint64_t>(src_a) + src_b + (carry_flag ? 1ULL : 0ULL)};
        carry_flag = result > 0xffffffff;
        return static_cast<uint32_t>(result);
    }
    case Macro::ALUOperation::Subtract: {
        const uint64_t result{static_cast<uint64_t>(src_a) - src_b};
        carry_flag = result < 0x100000000;
        return static_cast<uint32_t>(result);
    }
    case Macro::ALUOperation::SubtractWithBorrow: {
        const uint64_t result{static_cast<uint64_t>(src_a) - src_b - (carry_flag ? 0ULL : 1ULL)};
        carry_flag = result < 0x100000000;
        return static_cast<uint32_t>(result);
    }
    case Macro::ALUOperation::Xor:
        return src_a ^ src_b;
    case Macro::ALUOperation::Or:
        return src_a | src_b;
    case Macro::ALUOperation::And:
        return src_a & src_b;
    case Macro::ALUOperation::AndNot:
        return src_a & ~src_b;
    case Macro::ALUOperation::Nand:
        return ~(src_a & src_b);

    default:
        UNIMPLEMENTED_MSG("Unimplemented ALU operation {}", operation);
        return 0;
    }
}

void MacroInterpreterImpl::ProcessResult(Macro::ResultOperation operation, uint32_t reg, uint32_t result) {
    switch (operation) {
    case Macro::ResultOperation::IgnoreAndFetch:
        // Fetch parameter and ignore result.
        SetRegister(reg, FetchParameter());
        break;
    case Macro::ResultOperation::Move:
        // Move result.
        SetRegister(reg, result);
        break;
    case Macro::ResultOperation::MoveAndSetMethod:
        // Move result and use as Method Address.
        SetRegister(reg, result);
        SetMethodAddress(result);
        break;
    case Macro::ResultOperation::FetchAndSend:
        // Fetch parameter and send result.
        SetRegister(reg, FetchParameter());
        Send(result);
        break;
    case Macro::ResultOperation::MoveAndSend:
        // Move and send result.
        SetRegister(reg, result);
        Send(result);
        break;
    case Macro::ResultOperation::FetchAndSetMethod:
        // Fetch parameter and use result as Method Address.
        SetRegister(reg, FetchParameter());
        SetMethodAddress(result);
        break;
    case Macro::ResultOperation::MoveAndSetMethodFetchAndSend:
        // Move result and use as Method Address, then fetch and send parameter.
        SetRegister(reg, result);
        SetMethodAddress(result);
        Send(FetchParameter());
        break;
    case Macro::ResultOperation::MoveAndSetMethodSend:
        // Move result and use as Method Address, then send bits 12:17 of result.
        SetRegister(reg, result);
        SetMethodAddress(result);
        Send((result >> 12) & 0b111111);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented result operation {}", operation);
        break;
    }
}

bool MacroInterpreterImpl::EvaluateBranchCondition(Macro::BranchCondition cond, uint32_t value) const {
    switch (cond) {
    case Macro::BranchCondition::Zero:
        return value == 0;
    case Macro::BranchCondition::NotZero:
        return value != 0;
    }
    UNREACHABLE();
}

Macro::Opcode MacroInterpreterImpl::GetOpcode() const {
    // Every PC update is a multiple of four, including branch targets. Avoid a hot-path
    // assertion call in release builds while retaining the bounds check below.
    DEBUG_ASSERT((pc % sizeof(uint32_t)) == 0);
    // ASSERT is implemented as a non-inlined lambda. Check bounds in the hot path, but only
    // enter the reporting function for an invalid program counter.
    if (pc >= code_bytes) [[unlikely]] {
        ASSERT_MSG(false, "MME macro program counter is out of bounds");
        // Asserts may be non-fatal: end the macro instead of reading past its code.
        Macro::Opcode exit{};
        exit.operation.Assign(Macro::Operation::AddImmediate);
        exit.result_operation.Assign(Macro::ResultOperation::Move);
        exit.is_exit.Assign(1);
        return exit;
    }
    return {code_data[pc >> 2]};
}

uint32_t MacroInterpreterImpl::GetRegister(uint32_t register_id) const {
    // Opcode register selectors are 3-bit fields, so all values are in [0, 7].
    static_assert(Macro::NUM_MACRO_REGISTERS == 8);
    return registers[register_id];
}

void MacroInterpreterImpl::SetRegister(uint32_t register_id, uint32_t value) {
    // Register 0 is hardwired as the zero register; branchless write + clear avoids mispredicts.
    registers[register_id] = value;
    registers[0] = 0;
}

void MacroInterpreterImpl::SetMethodAddress(uint32_t address) {
    method_address.raw = address;
}

void MacroInterpreterImpl::Send(uint32_t value) {
    // A write to a macro method can recursively invoke ProcessMacro and reallocate or clear the
    // caller's macro_params vector. Preserve the original FIFO only for this uncommon case.
    if (method_address.address.Value() >= 0xE00 && !parameters_snapshotted) [[unlikely]] {
        stable_parameters.assign(parameters, parameters + num_parameters);
        parameters = stable_parameters.data();
        parameters_snapshotted = true;
    }
    maxwell3d.CallMethod(method_address.address, value, true);
    // Increment the method address by the method increment.
    method_address.address.Assign(method_address.address.Value() +
                                  method_address.increment.Value());
}

uint32_t MacroInterpreterImpl::Read(uint32_t method) const {
    return maxwell3d.GetFrontRegisterValue(method);
}

uint32_t MacroInterpreterImpl::FetchParameter() {
    if (next_parameter_index >= num_parameters) [[unlikely]] {
        ASSERT_MSG(false, "MME macro fetched beyond its parameter FIFO");
        return 0;
    }
    return parameters[next_parameter_index++];
}
} // Anonymous namespace

MacroInterpreter::MacroInterpreter(Engines::Maxwell3D& maxwell3d_)
    : MacroEngine{maxwell3d_}, maxwell3d{maxwell3d_} {}

std::unique_ptr<CachedMacro> MacroInterpreter::Compile(const std::vector<uint32_t>& code) {
    return std::make_unique<MacroInterpreterImpl>(maxwell3d, code);
}

} // namespace Tegra
