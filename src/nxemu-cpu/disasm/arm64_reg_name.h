#pragma once
#include "Arm64Instruction.h"

const char * ARM64ExtendName(Arm64Instruction::Operand::Extend Extend);
const char * ARM64RegisterName(Arm64Instruction::Operand::Reg Reg);
const char * ARM64ShiftName(Arm64Instruction::Operand::Shift Shift);
const char * ARM64ConditionCodeName(Arm64Instruction::Operand::ConditionCode Code);
const char * ARM64SysRegName(Arm64Instruction::InstructType InstructType, Arm64Instruction::Operand::SysReg Reg);
const char * ARM64DBarrierName(Arm64Instruction::Operand::DBarrier Barrier);
const char * ARM64PrefetchName(Arm64Instruction::Operand::PRFMV Prefetch);
const char * ARM64PStateName(Arm64Instruction::Operand::PState State);
const char * ARM64VasName(Arm64Instruction::Operand::Vas Vas);
const char * ARM64VessName(Arm64Instruction::Operand::Vess Vess);