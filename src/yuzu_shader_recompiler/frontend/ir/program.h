// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <vector>

#include "yuzu_shader_recompiler/frontend/ir/abstract_syntax_list.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_shader_recompiler/stage.h"

namespace Shader::IR {

struct DominatorTree {
    static constexpr u32 UNDEF_DOM = ~0u;

    u64 cfg_generation{0};
    BlockList rpo_blocks;
    std::vector<u32> pred_offsets;
    std::vector<u32> pred_indices;
    std::vector<u32> idom;
    std::vector<u32> dom_child_offsets;
    std::vector<u32> dom_child_indices;
    std::vector<u32> roots;

    [[nodiscard]] bool IsValid(u64 generation) const noexcept {
        return cfg_generation != 0 && cfg_generation == generation;
    }

    void Invalidate() noexcept {
        cfg_generation = 0;
    }
};

struct Program {
    AbstractSyntaxList syntax_list;
    BlockList blocks;
    BlockList post_order_blocks;
    Info info;
    Stage stage{};
    std::array<u32, 3> workgroup_size{};
    OutputTopology output_topology{};
    u32 output_vertices{};
    u32 invocations{};
    u32 local_memory_size{};
    u32 shared_memory_size{};
    bool shared_memory_16_to_12_packing{};
    bool is_geometry_passthrough{};

    // Monotonic mutation generations for strict invalidation of cached IR/CFG analyses.
    u64 ir_generation{1};
    u64 cfg_generation{1};
    u64 const_prop_generation{0};
    DominatorTree dominator_tree;

    void InvalidateIR() noexcept {
        ++ir_generation;
    }

    void InvalidateCFG() noexcept {
        ++cfg_generation;
        ++ir_generation;
        dominator_tree.Invalidate();
    }
};

[[nodiscard]] const DominatorTree& GetDominatorTree(Program& program);

[[nodiscard]] std::string DumpProgram(const Program& program);

} // namespace Shader::IR
