// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Core::NCE {

// True when the word is an allocated A64 instruction.
bool IsA64Instruction(uint32_t instruction);

} // namespace Core::NCE
