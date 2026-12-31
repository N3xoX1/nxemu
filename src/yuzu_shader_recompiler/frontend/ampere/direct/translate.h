// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/frontend/ampere/instruction.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_shader_recompiler/stage.h"

namespace Shader::Ampere {

/// Translates the Ampere instructions between two locations of a control flow graph block
void Translate(Environment& env, IR::Block* block, uint32_t location_begin, uint32_t location_end);

/// Translates every instruction of a program into scratch IR and throws NotImplementedException
/// at the first one the direct translator does not handle
void CheckTranslatable(std::span<const Instruction> instructions, Stage stage, const ProgramHeader& header);

} // namespace Shader::Ampere
