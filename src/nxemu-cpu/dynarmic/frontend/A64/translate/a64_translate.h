/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */
#pragma once

#include <functional>
#include <optional>
#include <vector>

#include <mcl/stdint.hpp>

#include "dynarmic/interface/A64/arch_features.h"

namespace Dynarmic {

namespace IR {
class Block;
}  // namespace IR

namespace A64 {

class LocationDescriptor;

using MemoryReadCodeFuncType = std::function<std::optional<u32>(u64 vaddr)>;

struct TranslatedInstruction {
    u64 pc;
    std::optional<u32> word;
    const char* name;
};

struct TranslationOptions {
    /// This changes what IR we emit when we translate an unpredictable instruction.
    /// If this is false, the ExceptionRaised IR instruction is emitted.
    /// If this is true, we define some behaviour for some instructions.
    bool define_unpredictable_behaviour = false;

    /// This tells the translator a wall clock will be used, thus allowing it
    /// to avoid writting certain unnecessary code only needed for cycle timers.
    bool wall_clock_cntpct = false;

    /// This changes what IR we emit when we translate a hint instruction.
    /// If this is false, we treat the instruction as a NOP.
    /// If this is true, we emit an ExceptionRaised instruction.
    bool hook_hint_instructions = true;

    /// This lets the translator go on after a forward conditional branch. The taken path
    /// becomes an A64SideExit instruction, so the backend must support it.
    bool side_exits = false;

    /// The atomics of FEAT_LSE become an exclusive load and store that starts again when the store fails,
    /// for a backend without the A64AtomicMemory and A64CompareAndSwapMemory instructions.
    bool atomics_as_exclusives = false;

    ArchFeature arch_features = no_arch_features;

    u8 virtual_address_bits = 48;

    std::vector<TranslatedInstruction>* guest_log = nullptr;

    bool HasFeature(ArchFeature feature) const
    {
        return (arch_features & feature) == feature;
    }
};

/**
 * This function translates instructions in memory into our intermediate representation.
 * @param descriptor The starting location of the basic block. Includes information like PC, FPCR state, &c.
 * @param memory_read_code The function we should use to read emulated memory.
 * @param options Configures how certain instructions are translated.
 * @return A translated basic block in the intermediate representation.
 */
void Translate(IR::Block& block, LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options);
IR::Block Translate(LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options);

// Stop at an already translated basic block in the same AOT graph.
void TranslateUntil(IR::Block& block, LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code,
                    TranslationOptions options, u64 end_pc);

/**
 * This function translates a single provided instruction into our intermediate representation.
 * @param block The block to append the IR for the instruction to.
 * @param descriptor The location of the instruction. Includes information like PC, FPCR state, &c.
 * @param instruction The instruction to translate.
 * @param options Configures how the instruction is translated.
 * @return The translated instruction translated to the intermediate representation.
 */
bool TranslateSingleInstruction(IR::Block & block, LocationDescriptor descriptor, u32 instruction,
                                const TranslationOptions & options);

}  // namespace A64
}  // namespace Dynarmic
