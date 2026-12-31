// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <unordered_map>
#include <vector>

#include "yuzu_shader_recompiler/frontend/ir/abstract_syntax_list.h"
#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/program_header.h"
#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_shader_recompiler/stage.h"

namespace Shader::IR {

struct DominatorTree {
    static constexpr uint32_t UNDEF_DOM = ~0u;

    uint64_t cfg_generation{0};
    BlockList rpo_blocks;
    std::vector<uint32_t> idom;
    std::vector<uint32_t> dom_child_offsets;
    std::vector<uint32_t> dom_child_indices;
    std::vector<uint32_t> roots;

    [[nodiscard]] bool IsValid(uint64_t generation) const noexcept {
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
    std::array<uint32_t, 3> workgroup_size{};
    OutputTopology output_topology{};
    uint32_t output_vertices{};
    uint32_t invocations{};
    uint32_t local_memory_size{};
    uint32_t shared_memory_size{};
    bool shared_memory_16_to_12_packing{};
    bool is_geometry_passthrough{};

    // Monotonic mutation generations for strict invalidation of cached IR/CFG analyses.
    uint64_t ir_generation{1};
    uint64_t cfg_generation{1};
    uint64_t const_prop_generation{0};
    DominatorTree dominator_tree;
    MeshInfo mesh{};
    /// Storage buffers that accesses left global can reach, for those known to stay within a few
    std::vector<std::vector<uint32_t>> global_memory_routes;
    std::unordered_map<const Inst*, uint32_t> global_memory_route;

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
