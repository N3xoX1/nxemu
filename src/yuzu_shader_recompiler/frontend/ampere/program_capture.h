// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "yuzu_shader_recompiler/frontend/ampere/lower_to_maxwell.h"

namespace Shader::Ampere {
class ProgramCaptureState {
public:
    enum class Result { Continue, Complete, InvalidTarget };
    static constexpr uint32_t MaximumInstructions = 65536;

    Result Observe(const Instruction& instruction, uint32_t index) {
        const uint32_t opcode = instruction.Bits(0, 12);
        const bool unconditional = instruction.Bits(12, 4) == 7;
        const bool after_unconditional_backward_branch = previous_unconditional_backward_branch;
        previous_unconditional_backward_branch = false;
        if (index < exit_setup.size()) {
            exit_setup[index] = instruction;
            if (index + 1 == exit_setup.size() &&
                std::all_of(exit_setup.begin(), exit_setup.end(), [](const Instruction& setup) {
                    return (setup.words[3] & 0xc00001ffU) == 0;
                }) &&
                exit_setup[0].words[0] == 0x0000734e &&
                exit_setup[0].words[1] == 0 && exit_setup[0].words[2] == 0 &&
                exit_setup[1].words[0] == 0x00037802 && exit_setup[1].words[2] == 0xf00 &&
                exit_setup[2].words[0] == 0x00007210 && exit_setup[2].words[1] == 3 &&
                exit_setup[2].words[2] == 0x07f1e0ff &&
                exit_setup[3].words[1] == 0xff &&
                ((exit_setup[3].words[0] == 0x01017210 &&
                  exit_setup[3].words[2] == 0x007fe4ff) ||
                 (exit_setup[3].words[0] == 0xff017224 &&
                  exit_setup[3].words[2] == 0x000e0401)) &&
                instruction.words[0] == 0x00007357 && instruction.words[1] == 0 &&
                instruction.words[2] == 0) {
                const uint32_t target = exit_setup[1].words[1];
                if (target < exit_setup.size() * 16 || target % 16 ||
                    target >= MaximumInstructions * 16)
                    return Result::InvalidTarget;
                last_forward_target = std::max(last_forward_target, target / 16);
            }
        }
        if (opcode == 0x944 || opcode == 0x947 || opcode == 0x945) {
            // BRA keeps its .DIV/.CONV mode in the offset's two low bits.
            const uint32_t low = instruction.words[1] & (opcode == 0x947 ? ~3U : ~0U);
            const uint64_t raw = low | (uint64_t{instruction.words[2] & 0x3ffff} << 32);
            const int64_t relative = opcode == 0x945 ? static_cast<int32_t>(instruction.words[1])
                                                : static_cast<int64_t>(raw << 14) >> 14;
            const int64_t target = int64_t{index} * 16 + 16 + relative;
            if (target < 0 || target % 16 || target >= MaximumInstructions * 16)
                return Result::InvalidTarget;
            const bool diverged_only = opcode == 0x947 && instruction.Bits(32, 2) == 2;
            // CALL.REL.NOINC (bit 86) pushes no return address, but its callee still returns
            // with RET.REL.NODEC through the link register set ahead of the call. A predicated one
            // is a loop-exit jump inside the program, as the lowering treats it: counted as a call,
            // its target would hold the main EXIT back and the capture would run on past the
            // shader.
            const bool noinc_jump = opcode == 0x944 && (instruction.words[2] & 0x400000) != 0 &&
                                    instruction.Bits(12, 4) != 7;
            const uint32_t prior_forward_target = last_forward_target;
            if (opcode == 0x944 && !noinc_jump) {
                last_call_target = std::max(last_call_target, static_cast<uint32_t>(target / 16));
            } else if (!diverged_only) {
                last_forward_target = std::max(last_forward_target, static_cast<uint32_t>(target / 16));
            }
            const bool unreachable_after_predicated_exit =
                predicated_exit_seen && after_unconditional_backward_branch &&
                prior_forward_target < index;
            if (opcode == 0x947 && unconditional && !diverged_only &&
                instruction.Bits(87, 4) == 7 && target == int64_t{index} * 16 &&
                (computed_branch ||
                 ((exit_seen || unreachable_after_predicated_exit) &&
                  index >= last_forward_target && index >= last_call_target)))
                return Result::Complete;
            if (opcode == 0x947 && unconditional && !diverged_only &&
                instruction.Bits(87, 4) == 7 && target < int64_t{index} * 16)
                previous_unconditional_backward_branch = true;
        }
        const bool any_exit = opcode == 0x94d && !instruction.Bits(84, 2);
        const bool unconditional_exit =
            any_exit && unconditional && instruction.Bits(87, 4) == 7;
        exit_seen |= unconditional_exit;
        predicated_exit_seen |= any_exit && !unconditional_exit;
        if (opcode == 0x949 || opcode == 0x958) computed_branch = true;
        if (computed_branch) return Result::Continue;
        if (unconditional_exit && index >= last_forward_target) {
            if (index >= last_call_target) return Result::Complete;
            main_exited = true;
        }
        if (opcode == 0x950 && unconditional && main_exited &&
            index >= last_call_target && index >= last_forward_target)
            return Result::Complete;
        return Result::Continue;
    }

    uint32_t LastForwardTarget() const { return last_forward_target; }
    uint32_t LastCallTarget() const { return last_call_target; }
    bool ComputedBranch() const { return computed_branch; }

private:
    std::array<Instruction, 5> exit_setup{};
    uint32_t last_call_target{};
    uint32_t last_forward_target{};
    bool main_exited{};
    bool computed_branch{};
    bool exit_seen{};
    bool predicated_exit_seen{};
    bool previous_unconditional_backward_branch{};
};
} // namespace Shader::Ampere
