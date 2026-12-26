// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <string_view>
#include <variant>
#include <vector>
#include <fmt/printf.h>
#include <cstdint>
#include "core/memory/dmnt_cheat_types.h"

namespace Core::Memory {

enum class CheatVmOpcodeType : uint32_t {
    StoreStatic = 0,
    BeginConditionalBlock = 1,
    EndConditionalBlock = 2,
    ControlLoop = 3,
    LoadRegisterStatic = 4,
    LoadRegisterMemory = 5,
    StoreStaticToAddress = 6,
    PerformArithmeticStatic = 7,
    BeginKeypressConditionalBlock = 8,

    // These are not implemented by Gateway's VM.
    PerformArithmeticRegister = 9,
    StoreRegisterToAddress = 10,
    Reserved11 = 11,

    // This is a meta entry, and not a real opcode.
    // This is to facilitate multi-nybble instruction decoding.
    ExtendedWidth = 12,

    // Extended width opcodes.
    BeginRegisterConditionalBlock = 0xC0,
    SaveRestoreRegister = 0xC1,
    SaveRestoreRegisterMask = 0xC2,
    ReadWriteStaticRegister = 0xC3,

    // This is a meta entry, and not a real opcode.
    // This is to facilitate multi-nybble instruction decoding.
    DoubleExtendedWidth = 0xF0,

    // Double-extended width opcodes.
    PauseProcess = 0xFF0,
    ResumeProcess = 0xFF1,
    DebugLog = 0xFFF,
};

enum class MemoryAccessType : uint32_t {
    MainNso = 0,
    Heap = 1,
    Alias = 2,
    Aslr = 3,
};

enum class ConditionalComparisonType : uint32_t {
    GT = 1,
    GE = 2,
    LT = 3,
    LE = 4,
    EQ = 5,
    NE = 6,
};

enum class RegisterArithmeticType : uint32_t {
    Addition = 0,
    Subtraction = 1,
    Multiplication = 2,
    LeftShift = 3,
    RightShift = 4,

    // These are not supported by Gateway's VM.
    LogicalAnd = 5,
    LogicalOr = 6,
    LogicalNot = 7,
    LogicalXor = 8,

    None = 9,
};

enum class StoreRegisterOffsetType : uint32_t {
    None = 0,
    Reg = 1,
    Imm = 2,
    MemReg = 3,
    MemImm = 4,
    MemImmReg = 5,
};

enum class CompareRegisterValueType : uint32_t {
    MemoryRelAddr = 0,
    MemoryOfsReg = 1,
    RegisterRelAddr = 2,
    RegisterOfsReg = 3,
    StaticValue = 4,
    OtherRegister = 5,
};

enum class SaveRestoreRegisterOpType : uint32_t {
    Restore = 0,
    Save = 1,
    ClearSaved = 2,
    ClearRegs = 3,
};

enum class DebugLogValueType : uint32_t {
    MemoryRelAddr = 0,
    MemoryOfsReg = 1,
    RegisterRelAddr = 2,
    RegisterOfsReg = 3,
    RegisterValue = 4,
};

union VmInt {
    uint8_t bit8;
    uint16_t bit16;
    uint32_t bit32;
    uint64_t bit64;
};

struct StoreStaticOpcode {
    uint32_t bit_width{};
    MemoryAccessType mem_type{};
    uint32_t offset_register{};
    uint64_t rel_address{};
    VmInt value{};
};

struct BeginConditionalOpcode {
    uint32_t bit_width{};
    MemoryAccessType mem_type{};
    ConditionalComparisonType cond_type{};
    uint64_t rel_address{};
    VmInt value{};
};

struct EndConditionalOpcode {
    bool is_else;
};

struct ControlLoopOpcode {
    bool start_loop{};
    uint32_t reg_index{};
    uint32_t num_iters{};
};

struct LoadRegisterStaticOpcode {
    uint32_t reg_index{};
    uint64_t value{};
};

struct LoadRegisterMemoryOpcode {
    uint32_t bit_width{};
    MemoryAccessType mem_type{};
    uint32_t reg_index{};
    bool load_from_reg{};
    uint64_t rel_address{};
};

struct StoreStaticToAddressOpcode {
    uint32_t bit_width{};
    uint32_t reg_index{};
    bool increment_reg{};
    bool add_offset_reg{};
    uint32_t offset_reg_index{};
    uint64_t value{};
};

struct PerformArithmeticStaticOpcode {
    uint32_t bit_width{};
    uint32_t reg_index{};
    RegisterArithmeticType math_type{};
    uint32_t value{};
};

struct BeginKeypressConditionalOpcode {
    uint32_t key_mask{};
};

struct PerformArithmeticRegisterOpcode {
    uint32_t bit_width{};
    RegisterArithmeticType math_type{};
    uint32_t dst_reg_index{};
    uint32_t src_reg_1_index{};
    uint32_t src_reg_2_index{};
    bool has_immediate{};
    VmInt value{};
};

struct StoreRegisterToAddressOpcode {
    uint32_t bit_width{};
    uint32_t str_reg_index{};
    uint32_t addr_reg_index{};
    bool increment_reg{};
    StoreRegisterOffsetType ofs_type{};
    MemoryAccessType mem_type{};
    uint32_t ofs_reg_index{};
    uint64_t rel_address{};
};

struct BeginRegisterConditionalOpcode {
    uint32_t bit_width{};
    ConditionalComparisonType cond_type{};
    uint32_t val_reg_index{};
    CompareRegisterValueType comp_type{};
    MemoryAccessType mem_type{};
    uint32_t addr_reg_index{};
    uint32_t other_reg_index{};
    uint32_t ofs_reg_index{};
    uint64_t rel_address{};
    VmInt value{};
};

struct SaveRestoreRegisterOpcode {
    uint32_t dst_index{};
    uint32_t src_index{};
    SaveRestoreRegisterOpType op_type{};
};

struct SaveRestoreRegisterMaskOpcode {
    SaveRestoreRegisterOpType op_type{};
    std::array<bool, 0x10> should_operate{};
};

struct ReadWriteStaticRegisterOpcode {
    uint32_t static_idx{};
    uint32_t idx{};
};

struct PauseProcessOpcode {};

struct ResumeProcessOpcode {};

struct DebugLogOpcode {
    uint32_t bit_width{};
    uint32_t log_id{};
    DebugLogValueType val_type{};
    MemoryAccessType mem_type{};
    uint32_t addr_reg_index{};
    uint32_t val_reg_index{};
    uint32_t ofs_reg_index{};
    uint64_t rel_address{};
};

struct UnrecognizedInstruction {
    CheatVmOpcodeType opcode{};
};

struct CheatVmOpcode {
    bool begin_conditional_block{};
    std::variant<StoreStaticOpcode, BeginConditionalOpcode, EndConditionalOpcode, ControlLoopOpcode,
                 LoadRegisterStaticOpcode, LoadRegisterMemoryOpcode, StoreStaticToAddressOpcode,
                 PerformArithmeticStaticOpcode, BeginKeypressConditionalOpcode,
                 PerformArithmeticRegisterOpcode, StoreRegisterToAddressOpcode,
                 BeginRegisterConditionalOpcode, SaveRestoreRegisterOpcode,
                 SaveRestoreRegisterMaskOpcode, ReadWriteStaticRegisterOpcode, PauseProcessOpcode,
                 ResumeProcessOpcode, DebugLogOpcode, UnrecognizedInstruction>
        opcode{};
};

class DmntCheatVm {
public:
    /// Helper Type for DmntCheatVm <=> yuzu Interface
    class Callbacks {
    public:
        virtual ~Callbacks();

        virtual void MemoryReadUnsafe(uint64_t address, void* data, uint64_t size) = 0;
        virtual void MemoryWriteUnsafe(uint64_t address, const void* data, uint64_t size) = 0;

        virtual uint64_t HidKeysDown() = 0;

        virtual void PauseProcess() = 0;
        virtual void ResumeProcess() = 0;

        virtual void DebugLog(uint8_t id, uint64_t value) = 0;
        virtual bool CommandLoggingEnabled() const { return false; }
        virtual void CommandLog(std::string_view data) = 0;
        virtual void BeginCheat(uint32_t) {}
    };

    static constexpr std::size_t MaximumProgramOpcodeCount = MaxCheatProgramOpcodes;
    static constexpr std::size_t MaximumDecodedInstructions = 1 << 17;
    static constexpr std::size_t NumRegisters = 0x10;
    static constexpr std::size_t NumReadableStaticRegisters = 0x80;
    static constexpr std::size_t NumWritableStaticRegisters = 0x80;
    static constexpr std::size_t NumStaticRegisters =
        NumReadableStaticRegisters + NumWritableStaticRegisters;

    explicit DmntCheatVm(std::unique_ptr<Callbacks> callbacks_);
    ~DmntCheatVm();

    std::size_t GetProgramSize() const {
        return this->num_opcodes;
    }

    bool LoadProgram(const std::vector<CheatEntry>& cheats, bool keep_current_on_error = false);
    void Execute(const CheatProcessMetadata& metadata);
    bool HasLoadedCheat(uint32_t id) const;

private:
    std::unique_ptr<Callbacks> callbacks;

    std::size_t num_opcodes = 0;
    std::size_t instruction_ptr = 0;
    std::size_t condition_depth = 0;
    std::size_t remaining_instructions = 0;
    bool decode_success = false;
    bool reads_input{};
    bool budget_exhausted = false;
    std::vector<uint32_t> program;
    struct ProgramEntry {
        size_t start;
        uint32_t id;
    };
    std::vector<ProgramEntry> program_entries;
    std::array<uint64_t, NumRegisters> registers{};
    std::array<uint64_t, NumRegisters> saved_values{};
    std::array<uint64_t, NumStaticRegisters> static_registers{};
    std::array<std::size_t, NumRegisters> loop_tops{};

    bool DecodeNextOpcode(CheatVmOpcode& out);
    void SkipConditionalBlock(bool is_if);
    void ResetState();

    // For implementing the DebugLog opcode.
    void DebugLog(uint32_t log_id, uint64_t value);

    void LogOpcode(const CheatVmOpcode& opcode);

    static uint64_t GetVmInt(VmInt value, uint32_t bit_width);
    static uint64_t GetCheatProcessAddress(const CheatProcessMetadata& metadata,
                                      MemoryAccessType mem_type, uint64_t rel_address);
};

}; // namespace Core::Memory
