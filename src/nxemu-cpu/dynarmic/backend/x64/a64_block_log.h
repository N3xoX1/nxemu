/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <string>
#include <vector>

#include <mcl/stdint.hpp>

#include "dynarmic/frontend/A64/translate/a64_translate.h"

namespace Dynarmic::IR {
class Block;
}  // namespace Dynarmic::IR

namespace Dynarmic::Backend::X64 {

struct A64BlockLog {
    std::vector<A64::TranslatedInstruction> guest;
    size_t ir_after_translation = 0;
    const u8* entrypoint = nullptr;
    std::vector<const u8*> inst_starts;
    const u8* exit_begin = nullptr;
    const u8* exit_end = nullptr;
    const u8* far_begin = nullptr;
    const u8* far_end = nullptr;
};

std::string FormatA64BlockLog(const IR::Block& block, const A64BlockLog& log);

}  // namespace Dynarmic::Backend::X64
