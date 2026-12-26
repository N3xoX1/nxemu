// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <map>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "yuzu_shader_recompiler/frontend/ir/basic_block.h"
#include "yuzu_shader_recompiler/frontend/ir/program.h"
#include "yuzu_shader_recompiler/frontend/ir/value.h"

namespace Shader::IR {
namespace {

/// Arrays a dominator tree is built with, kept by each compiler thread between programs
struct DominatorScratch {
    std::vector<std::pair<uint32_t, uint32_t>> edges;
    std::vector<uint32_t> succ_counts;
    std::vector<uint32_t> succ_offsets;
    std::vector<uint32_t> succ_indices;
    std::vector<uint32_t> succ_cursor;
    std::vector<uint8_t> visited;
    std::vector<uint32_t> post_order;
    std::vector<std::pair<uint32_t, uint32_t>> dfs_stack;
    std::vector<uint32_t> blk_to_rpo;
    std::vector<uint32_t> pred_counts;
    std::vector<uint32_t> pred_offsets;
    std::vector<uint32_t> pred_indices;
    std::vector<uint32_t> pred_cursor;
    std::vector<uint32_t> child_counts;
    std::vector<uint32_t> child_cursor;

    void TrimOversized() {
        constexpr size_t kMaxRetainedEdges = 8192;
        if (edges.capacity() > kMaxRetainedEdges || pred_indices.capacity() > kMaxRetainedEdges) {
            *this = {};
        }
    }
};

} // Anonymous namespace

const DominatorTree& GetDominatorTree(Program& program) {
    DominatorTree& tree{program.dominator_tree};
    if (tree.IsValid(program.cfg_generation)) {
        return tree;
    }

    tree.rpo_blocks.clear();
    tree.idom.clear();
    tree.dom_child_offsets.clear();
    tree.dom_child_indices.clear();
    tree.roots.clear();

    const BlockList& scan_blocks{
        program.syntax_list.empty() ? program.post_order_blocks : program.blocks};
    if (scan_blocks.empty()) {
        tree.cfg_generation = program.cfg_generation;
        return tree;
    }

    thread_local DominatorScratch scratch;
    struct ScratchTrimGuard {
        DominatorScratch& ref;
        ~ScratchTrimGuard() {
            ref.TrimOversized();
        }
    } trim_guard{scratch};
    std::vector<uint32_t>& pred_offsets{scratch.pred_offsets};
    std::vector<uint32_t>& pred_indices{scratch.pred_indices};

    if (!program.syntax_list.empty()) {
        const uint32_t nb{static_cast<uint32_t>(program.blocks.size())};
        for (uint32_t i = 0; i < nb; ++i) {
            program.blocks[i]->SetDenseIndex(i);
        }

        const auto lookup_blk = [&](const Block* b) -> uint32_t {
            if (!b) {
                return DominatorTree::UNDEF_DOM;
            }
            const uint32_t idx{b->DenseIndex()};
            return (idx < nb && program.blocks[idx] == b) ? idx : DominatorTree::UNDEF_DOM;
        };

        // Collect directed CFG edges from syntax_list in a single pass.
        std::vector<std::pair<uint32_t, uint32_t>>& edges{scratch.edges};
        edges.clear();
        edges.reserve(static_cast<size_t>(nb) * 2u);
        std::vector<uint32_t>& succ_counts{scratch.succ_counts};
        succ_counts.assign(nb, 0);

        const auto add_edge = [&](const Block* from, const Block* to) {
            const uint32_t u{lookup_blk(from)};
            const uint32_t v{lookup_blk(to)};
            if (u != DominatorTree::UNDEF_DOM && v != DominatorTree::UNDEF_DOM) {
                edges.emplace_back(u, v);
                ++succ_counts[u];
            }
        };

        Block* current_block{nullptr};
        for (const AbstractSyntaxNode& node : program.syntax_list) {
            switch (node.type) {
            case AbstractSyntaxNode::Type::Block:
                if (current_block) {
                    add_edge(current_block, node.data.block);
                }
                current_block = node.data.block;
                break;
            case AbstractSyntaxNode::Type::If:
                if (current_block) {
                    add_edge(current_block, node.data.if_node.body);
                    add_edge(current_block, node.data.if_node.merge);
                }
                current_block = nullptr;
                break;
            case AbstractSyntaxNode::Type::Loop:
                if (current_block) {
                    add_edge(current_block, node.data.loop.body);
                }
                current_block = nullptr;
                break;
            case AbstractSyntaxNode::Type::Break:
                if (current_block) {
                    add_edge(current_block, node.data.break_node.merge);
                    add_edge(current_block, node.data.break_node.skip);
                }
                current_block = nullptr;
                break;
            case AbstractSyntaxNode::Type::EndIf:
                if (current_block) {
                    add_edge(current_block, node.data.end_if.merge);
                }
                current_block = nullptr;
                break;
            case AbstractSyntaxNode::Type::Repeat:
                if (current_block) {
                    add_edge(current_block, node.data.repeat.loop_header);
                    add_edge(current_block, node.data.repeat.merge);
                }
                current_block = nullptr;
                break;
            case AbstractSyntaxNode::Type::Return:
            case AbstractSyntaxNode::Type::Unreachable:
                current_block = nullptr;
                break;
            }
        }

        // Build flat CSR successor adjacency list.
        std::vector<uint32_t>& succ_offsets{scratch.succ_offsets};
        succ_offsets.assign(static_cast<size_t>(nb) + 1u, 0);
        for (uint32_t i = 0; i < nb; ++i) {
            succ_offsets[i + 1u] = succ_offsets[i] + succ_counts[i];
        }
        std::vector<uint32_t>& succ_indices{scratch.succ_indices};
        succ_indices.assign(edges.size(), 0);
        std::vector<uint32_t>& succ_cursor{scratch.succ_cursor};
        succ_cursor.assign(succ_offsets.begin(), succ_offsets.begin() + nb);
        for (const auto& [u, v] : edges) {
            succ_indices[succ_cursor[u]++] = v;
        }

        // Iterative DFS post-order from block 0 to produce true RPO over reachable blocks.
        std::vector<uint8_t>& visited{scratch.visited};
        visited.assign(nb, 0);
        std::vector<uint32_t>& post_order{scratch.post_order};
        post_order.clear();
        post_order.reserve(nb);
        std::vector<std::pair<uint32_t, uint32_t>>& dfs_stack{scratch.dfs_stack};
        dfs_stack.clear();
        dfs_stack.reserve(nb);
        dfs_stack.emplace_back(0u, succ_offsets[0]);
        visited[0] = 1;
        while (!dfs_stack.empty()) {
            auto& [u, edge_it] = dfs_stack.back();
            const uint32_t edge_end{succ_offsets[u + 1u]};
            if (edge_it < edge_end) {
                const uint32_t v{succ_indices[edge_it++]};
                if (!visited[v]) {
                    visited[v] = 1;
                    dfs_stack.emplace_back(v, succ_offsets[v]);
                }
            } else {
                post_order.push_back(u);
                dfs_stack.pop_back();
            }
        }

        const uint32_t nr{static_cast<uint32_t>(post_order.size())};
        tree.rpo_blocks.resize(nr);
        std::vector<uint32_t>& blk_to_rpo{scratch.blk_to_rpo};
        blk_to_rpo.assign(nb, DominatorTree::UNDEF_DOM);
        for (uint32_t i = 0; i < nr; ++i) {
            const uint32_t b_idx{post_order[nr - 1u - i]};
            tree.rpo_blocks[i] = program.blocks[b_idx];
            blk_to_rpo[b_idx] = i;
        }

        // Build flat CSR predecessors in RPO space.
        std::vector<uint32_t>& pred_counts{scratch.pred_counts};
        pred_counts.assign(nr, 0);
        for (const auto& [u, v] : edges) {
            const uint32_t ru{blk_to_rpo[u]};
            const uint32_t rv{blk_to_rpo[v]};
            if (ru != DominatorTree::UNDEF_DOM && rv != DominatorTree::UNDEF_DOM) {
                ++pred_counts[rv];
            }
        }
        pred_offsets.assign(static_cast<size_t>(nr) + 1u, 0);
        for (uint32_t i = 0; i < nr; ++i) {
            pred_offsets[i + 1u] = pred_offsets[i] + pred_counts[i];
        }
        pred_indices.resize(pred_offsets[nr]);
        std::vector<uint32_t>& pred_cursor{scratch.pred_cursor};
        pred_cursor.assign(pred_offsets.begin(), pred_offsets.begin() + nr);
        for (const auto& [u, v] : edges) {
            const uint32_t ru{blk_to_rpo[u]};
            const uint32_t rv{blk_to_rpo[v]};
            if (ru != DominatorTree::UNDEF_DOM && rv != DominatorTree::UNDEF_DOM) {
                pred_indices[pred_cursor[rv]++] = ru;
            }
        }
    } else {
        const uint32_t n{static_cast<uint32_t>(program.post_order_blocks.size())};
        tree.rpo_blocks.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            Block* const b{program.post_order_blocks[n - 1u - i]};
            tree.rpo_blocks[i] = b;
            b->SetDenseIndex(i);
        }
        pred_offsets.assign(static_cast<size_t>(n) + 1u, 0);
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t count{0};
            for (Block* const pred : tree.rpo_blocks[i]->ImmPredecessors()) {
                const uint32_t p{pred->DenseIndex()};
                if (p < n && tree.rpo_blocks[p] == pred) {
                    ++count;
                }
            }
            pred_offsets[i + 1u] = pred_offsets[i] + count;
        }
        pred_indices.resize(pred_offsets[n]);
        uint32_t cursor{0};
        for (uint32_t i = 0; i < n; ++i) {
            for (Block* const pred : tree.rpo_blocks[i]->ImmPredecessors()) {
                const uint32_t p{pred->DenseIndex()};
                if (p < n && tree.rpo_blocks[p] == pred) {
                    pred_indices[cursor++] = p;
                }
            }
        }
    }

    const uint32_t n{static_cast<uint32_t>(tree.rpo_blocks.size())};
    if (n == 0) {
        tree.cfg_generation = program.cfg_generation;
        return tree;
    }

    // Cooper-Harvey-Kennedy iterative immediate dominator computation.
    tree.idom.assign(n, DominatorTree::UNDEF_DOM);
    tree.idom[0] = 0;

    const auto intersect = [&](uint32_t b1, uint32_t b2) -> uint32_t {
        while (b1 != b2) {
            while (b1 > b2) {
                b1 = tree.idom[b1];
            }
            while (b2 > b1) {
                b2 = tree.idom[b2];
            }
        }
        return b1;
    };

    bool changed{true};
    while (changed) {
        changed = false;
        for (uint32_t i = 1; i < n; ++i) {
            uint32_t new_idom{DominatorTree::UNDEF_DOM};
            const uint32_t p_begin{pred_offsets[i]};
            const uint32_t p_end{pred_offsets[i + 1u]};
            for (uint32_t pi = p_begin; pi < p_end; ++pi) {
                const uint32_t p{pred_indices[pi]};
                if (tree.idom[p] == DominatorTree::UNDEF_DOM) {
                    continue;
                }
                new_idom = (new_idom == DominatorTree::UNDEF_DOM) ? p : intersect(p, new_idom);
            }
            if (new_idom != DominatorTree::UNDEF_DOM && tree.idom[i] != new_idom) {
                tree.idom[i] = new_idom;
                changed = true;
            }
        }
    }

    // Build flat CSR dominator-tree children.
    std::vector<uint32_t>& child_counts{scratch.child_counts};
    child_counts.assign(n, 0);
    tree.roots.push_back(0);
    for (uint32_t i = 1; i < n; ++i) {
        if (tree.idom[i] != DominatorTree::UNDEF_DOM && tree.idom[i] != i) {
            ++child_counts[tree.idom[i]];
        } else {
            tree.roots.push_back(i);
        }
    }
    tree.dom_child_offsets.assign(static_cast<size_t>(n) + 1u, 0);
    for (uint32_t i = 0; i < n; ++i) {
        tree.dom_child_offsets[i + 1u] = tree.dom_child_offsets[i] + child_counts[i];
    }
    tree.dom_child_indices.resize(tree.dom_child_offsets[n]);
    std::vector<uint32_t>& child_cursor{scratch.child_cursor};
    child_cursor.assign(tree.dom_child_offsets.begin(), tree.dom_child_offsets.begin() + n);
    for (uint32_t i = 1; i < n; ++i) {
        if (tree.idom[i] != DominatorTree::UNDEF_DOM && tree.idom[i] != i) {
            tree.dom_child_indices[child_cursor[tree.idom[i]]++] = i;
        }
    }

    tree.cfg_generation = program.cfg_generation;
    return tree;
}

std::string DumpProgram(const Program& program) {
    size_t index{0};
    std::map<const IR::Inst*, size_t> inst_to_index;
    std::map<const IR::Block*, size_t> block_to_index;

    for (const IR::Block* const block : program.blocks) {
        block_to_index.emplace(block, index);
        ++index;
    }
    std::string ret;
    for (Block* const block : program.blocks) {
        ret += IR::DumpBlock(*block, block_to_index, inst_to_index, index) + '\n';
    }
    return ret;
}

} // namespace Shader::IR
