// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <span>
#include <unordered_map>
#include <vector>
#include "common/bit_field.h"
#include <cstdint>

namespace VideoCapture {
class StateAccess;
}

namespace Tegra {

namespace Engines {
class Maxwell3D;
}

namespace Macro {
constexpr std::size_t NUM_MACRO_REGISTERS = 8;

// The hardware MME's variable 32-bit shifts use the low five bits of the shift count.
// This also matches the x64 JIT, where the host shift instruction masks CL automatically.
constexpr uint32_t MaskShiftCount(uint32_t count) {
    return count & 31U;
}

enum class Operation : uint32_t {
    ALU = 0,
    AddImmediate = 1,
    ExtractInsert = 2,
    ExtractShiftLeftImmediate = 3,
    ExtractShiftLeftRegister = 4,
    Read = 5,
    Unused = 6, // This operation doesn't seem to be a valid encoding.
    Branch = 7,
};

enum class ALUOperation : uint32_t {
    Add = 0,
    AddWithCarry = 1,
    Subtract = 2,
    SubtractWithBorrow = 3,
    // Operations 4-7 don't seem to be valid encodings.
    Xor = 8,
    Or = 9,
    And = 10,
    AndNot = 11,
    Nand = 12
};

enum class ResultOperation : uint32_t {
    IgnoreAndFetch = 0,
    Move = 1,
    MoveAndSetMethod = 2,
    FetchAndSend = 3,
    MoveAndSend = 4,
    FetchAndSetMethod = 5,
    MoveAndSetMethodFetchAndSend = 6,
    MoveAndSetMethodSend = 7
};

enum class BranchCondition : uint32_t {
    Zero = 0,
    NotZero = 1,
};

union Opcode {
    uint32_t raw;
    BitField<0, 3, Operation> operation;
    BitField<4, 3, ResultOperation> result_operation;
    BitField<4, 1, BranchCondition> branch_condition;
    // If set on a branch, then the branch doesn't have a delay slot.
    BitField<5, 1, uint32_t> branch_annul;
    BitField<7, 1, uint32_t> is_exit;
    BitField<8, 3, uint32_t> dst;
    BitField<11, 3, uint32_t> src_a;
    BitField<14, 3, uint32_t> src_b;
    // The signed immediate overlaps the second source operand and the alu operation.
    BitField<14, 18, int32_t> immediate;

    BitField<17, 5, ALUOperation> alu_operation;

    // Bitfield instructions data
    BitField<17, 5, uint32_t> bf_src_bit;
    BitField<22, 5, uint32_t> bf_size;
    BitField<27, 5, uint32_t> bf_dst_bit;

    uint32_t GetBitfieldMask() const {
        return (uint32_t{1} << bf_size) - 1;
    }

    int32_t GetBranchTarget() const {
        return static_cast<int32_t>(immediate * sizeof(uint32_t));
    }
};

union MethodAddress {
    uint32_t raw;
    BitField<0, 12, uint32_t> address;
    BitField<12, 6, uint32_t> increment;
};

} // namespace Macro

class HLEMacro;

class CachedMacro {
public:
    virtual ~CachedMacro() = default;
    /**
     * Executes the macro code with the specified input parameters.
     *
     * @param parameters The parameters of the macro
     * @param method     The method to execute
     */
    virtual void Execute(const std::vector<uint32_t>& parameters, uint32_t method) = 0;

    /// HLE macros only. How many parameters the macro reads whatever they are.
    virtual uint32_t ParameterCount() const {
        return 0;
    }

    /// HLE macros only. Applies to the decode side registers the register writes that Execute
    /// leaves on the execute side registers.
    virtual void FrontEffects([[maybe_unused]] const std::vector<uint32_t>& parameters,
                              [[maybe_unused]] bool params_dirty) {}

    /// HLE macros only. True when FrontEffects needs the parameters refreshed from memory
    /// when they may have been written by the GPU.
    virtual bool FrontEffectsUseParameters() const {
        return true;
    }

    /// HLE macros only. Registers whose value after Execute depends on the path Execute takes at
    /// run time. Decode waits for Execute and copies these actual results before continuing.
    virtual std::span<const uint32_t> FrontEffectRegisters() const {
        return {};
    }

    /// HLE macros only. True when, for these final parameters, Execute never changes the
    /// FrontEffectRegisters on this backend. Otherwise decode marks them stale and reads them
    /// back from the execute side when it needs them.
    virtual bool FrontKeepsEffectRegisters([[maybe_unused]] const std::vector<uint32_t>& parameters) const {
        return false;
    }

    /// HLE macros only. Decode side: when Execute only writes plain registers, queues them as
    /// register writes instead of a macro call and returns true. The parameters are final.
    /// Returning false must leave nothing queued, so decide before the first write.
    virtual bool LowerToWrites([[maybe_unused]] const std::vector<uint32_t>& parameters) {
        return false;
    }

    /// HLE macros only. False when Execute writes only registers whose effects the GPU IR
    /// declares, or raises Maxwell3D's undeclared effects itself.
    virtual bool ChangesDrawState() const {
        return true;
    }

    /// HLE macros only. True when Execute must run without the rasterizer's draw locks held, like
    /// a clear method does. Macros that change draw state release them too.
    virtual bool ReleasesDrawLocks() const {
        return ChangesDrawState();
    }

    /// HLE macros only. False when Execute never draws or clears: the GPU IR queues its blocks
    /// only before the macros that do.
    virtual bool Draws() const {
        return true;
    }

    /// HLE macros only. KindMask of the GPU IR blocks (see ir_types.h) that read a register
    /// Execute leaves changed.
    virtual uint32_t WrittenIrKinds() const {
        return ~0U;
    }

    /// Passes every write Execute makes to Maxwell3D::FrontMemoryWrite, false when it can't name them
    virtual bool FrontMemoryWrites([[maybe_unused]] const std::vector<uint32_t>& parameters,
                                   [[maybe_unused]] bool params_final) {
        return false;
    }
};

class MacroEngine {
public:
    friend class ::VideoCapture::StateAccess;
    explicit MacroEngine(Engines::Maxwell3D& maxwell3d);
    virtual ~MacroEngine();

    // Store the uploaded macro code to compile them when they're called.
    void AddCode(uint32_t method, uint32_t data);

    // Clear the code associated with a method.
    void ClearCode(uint32_t method);

    // Compiles the macro if its not in the cache, and executes the compiled macro
    void Execute(uint32_t method, const std::vector<uint32_t>& parameters);

protected:
    virtual std::unique_ptr<CachedMacro> Compile(const std::vector<uint32_t>& code) = 0;

private:
    /// The parameters of a call, or a copy completed with zeros when the guest gave too few
    const std::vector<uint32_t>& CompleteParameters(const std::vector<uint32_t>& parameters, uint32_t count);

    struct CacheInfo {
        std::unique_ptr<CachedMacro> lle_program{};
        std::unique_ptr<CachedMacro> hle_program{};
        uint64_t hash{};
        bool has_hle_program{};
        uint32_t parameter_count{};
    };

    /// Direct lookup of compiled macros by code position, kept in sync with macro_cache. It avoids
    /// a hash-table probe on every macro call; positions outside the table use macro_cache.
    struct FastEntry {
        CachedMacro* program{};
        bool is_lle{};
        uint32_t parameter_count{};
    };
    static constexpr std::size_t FAST_LOOKUP_SIZE = 0x2000;

    std::unordered_map<uint32_t, CacheInfo> macro_cache;
    std::vector<FastEntry> fast_lookup;
    std::unordered_map<uint32_t, std::vector<uint32_t>> uploaded_macro_code;
    std::unique_ptr<HLEMacro> hle_macros;
    std::vector<uint32_t> completed_parameters;
    Engines::Maxwell3D& maxwell3d;
};

std::unique_ptr<MacroEngine> GetMacroEngine(Engines::Maxwell3D& maxwell3d);

} // namespace Tegra
