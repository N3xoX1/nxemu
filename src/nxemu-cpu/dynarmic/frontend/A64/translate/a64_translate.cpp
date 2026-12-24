/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/a64_translate.h"

#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/decoder/a64.h"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::A64 {

template<bool Bounded>
static void TranslateImpl(IR::Block& block, LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code,
                          TranslationOptions options, u64 end_pc) {
    const bool single_step = descriptor.SingleStepping();

    std::vector<TranslatedInstruction>* const guest_log = options.guest_log;
    TranslatorVisitor visitor{block, descriptor, std::move(options)};

    bool should_continue = true;
    do {
        const u64 pc = visitor.ir.current_location->PC();

        const std::optional<u32> instruction = memory_read_code(pc);
        const char* name = nullptr;
        if (instruction) {
            if (auto decoder = Decode<TranslatorVisitor>(*instruction)) {
                name = decoder->get().GetName();
                should_continue = decoder->get().call(visitor, *instruction);
            } else {
                should_continue = visitor.RaiseException(Exception::UnallocatedEncoding);
            }
        } else {
            should_continue = visitor.RaiseException(Exception::NoExecuteFault);
        }

        if (guest_log) {
            const unsigned guest_index = static_cast<unsigned>(guest_log->size());
            guest_log->push_back({pc, instruction, name});
            for (IR::Block::reverse_iterator it = block.rbegin(); it != block.rend() && it->GetGuestIndex() == IR::Inst::no_guest_index; ++it) {
                it->SetGuestIndex(guest_index);
            }
        }

        visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
        block.CycleCount()++;
    } while (should_continue && !single_step && (!Bounded || visitor.ir.current_location->PC() != end_pc));

    if (should_continue) {
        visitor.ir.SetTerm(IR::Term::LinkBlock{*visitor.ir.current_location});
    }

    ASSERT_MSG(block.HasTerminal(), "Terminal has not been set");

    block.SetEndLocation(*visitor.ir.current_location);
}

void Translate(IR::Block& block, LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options) {
    TranslateImpl<false>(block, descriptor, std::move(memory_read_code), options, 0);
}

void TranslateUntil(IR::Block& block, LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code,
                    TranslationOptions options, u64 end_pc) {
    TranslateImpl<true>(block, descriptor, std::move(memory_read_code), options, end_pc);
}

IR::Block Translate(LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options) {
    IR::Block block{descriptor};
    Translate(block, descriptor, std::move(memory_read_code), std::move(options));
    return block;
}

bool TranslateSingleInstruction(IR::Block & block, LocationDescriptor descriptor, u32 instruction,
                                const TranslationOptions & options)
{
    TranslatorVisitor visitor{block, descriptor, options};

    bool should_continue = true;
    if (auto decoder = Decode<TranslatorVisitor>(instruction)) {
        should_continue = decoder->get().call(visitor, instruction);
    } else {
        should_continue = visitor.InterpretThisInstruction();
    }

    visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
    block.CycleCount()++;

    block.SetEndLocation(*visitor.ir.current_location);

    return should_continue;
}

}  // namespace Dynarmic::A64
