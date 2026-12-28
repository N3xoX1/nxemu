// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace NxCpu::Aot::Cfg {

// BuildFunction places the entry first, then the remaining blocks in PC order.
// Merging and compaction preserve this order.
template<class Blocks>
int Find(const Blocks& blocks, uint64_t pc) {
    if (blocks.empty()) return -1;
    if (blocks.front().pc == pc) return 0;
    typename Blocks::const_iterator it = std::lower_bound(blocks.begin() + 1, blocks.end(), pc,
                               [](const auto& b, uint64_t addr) { return b.pc < addr; });
    return it != blocks.end() && it->pc == pc ? static_cast<int>(it - blocks.begin()) : -1;
}

// Iterative Kosaraju. A back edge goes to the same or an earlier block of its component: every cycle has
// one, whatever the order of the blocks and even with irreducible control flow. In address order it is the
// branch at the bottom of the loop, also when the function enters the loop in the middle. `entered` gets the
// other choice, the blocks where a depth-first walk closes a loop: where the function enters it.
// The reverse traversal also marks all members for pin selection.
using Edges = std::vector<std::vector<size_t>>;
inline bool MarkLoops(const Edges& succ, const Edges& pred, std::vector<bool>& header,
                      std::vector<bool>& member, std::vector<std::pair<size_t, size_t>>* back_edges = nullptr,
                      std::vector<bool>* entered = nullptr) {
    const size_t n = succ.size();
    header.assign(n, false);
    member.assign(n, false);
    if (entered) entered->assign(n, false);
    if (!n) return false;
    std::vector<size_t> next(n), order, stack{0};
    bool cyclic = false;
    std::vector<unsigned char> seen(n);
    seen[0] = true;
    while (!stack.empty()) {
        const size_t u = stack.back();
        if (next[u] == succ[u].size()) {
            stack.pop_back();
            seen[u] = 2;
            order.push_back(u);
        } else {
            const size_t v = succ[u][next[u]++];
            if (!seen[v]) {
                seen[v] = true;
                stack.push_back(v);
            } else if (seen[v] == 1 && entered) {
                (*entered)[v] = true;
            }
        }
    }
    std::vector<size_t> component(n, n);
    while (!order.empty()) {
        const size_t root = order.back();
        order.pop_back();
        if (component[root] != n) continue;
        component[root] = root;
        stack.push_back(root);
        for (size_t j = 0; j < stack.size(); ++j) {
            const size_t v = stack[j];
            for (size_t u : pred[v]) {
                if (!seen[u]) continue;
                if (component[u] == n) {
                    component[u] = root;
                    stack.push_back(u);
                }
            }
        }
        for (size_t u : stack) {
            for (size_t v : succ[u]) {
                if (v > u || component[v] != root) continue;
                header[v] = member[u] = cyclic = true;
                if (back_edges) back_edges->push_back({u, v});
            }
            member[u] = member[u] || stack.size() > 1;
        }
        stack.clear();
    }
    return cyclic;
}

struct NaturalLoop {
    size_t header = 0;
    std::vector<size_t> blocks;  // includes header; verified single-entry
};

// Cooper-Harvey-Kennedy iterative dominators + single-entry natural loop extraction.
// Populates `loops` (for headers h > 0) and `depth[bi]` (number of natural loops containing bi).
inline void FindNaturalLoops(const Edges& succ, const Edges& pred, std::vector<NaturalLoop>& loops,
                             std::vector<int>& depth) {
    const size_t n = succ.size();
    loops.clear();
    depth.assign(n, 0);
    if (n < 2) return;

    // 1. Iterative DFS postorder -> reverse postorder (RPO) over blocks reachable from 0.
    std::vector<size_t> postorder;
    postorder.reserve(n);
    std::vector<unsigned char> seen(n, 0);
    std::vector<size_t> next_edge(n, 0);
    std::vector<size_t> dfs_stack{0};
    seen[0] = 1;
    while (!dfs_stack.empty()) {
        const size_t u = dfs_stack.back();
        if (next_edge[u] == succ[u].size()) {
            dfs_stack.pop_back();
            postorder.push_back(u);
        } else {
            const size_t v = succ[u][next_edge[u]++];
            if (!seen[v]) {
                seen[v] = 1;
                dfs_stack.push_back(v);
            }
        }
    }
    const size_t n_reach = postorder.size();
    std::vector<size_t> rpo(n_reach);
    std::vector<int> rpo_num(n, -1);
    for (size_t i = 0; i < n_reach; ++i) {
        const size_t bi = postorder[n_reach - 1 - i];
        rpo[i] = bi;
        rpo_num[bi] = static_cast<int>(i);
    }

    // 2. Iterative immediate dominators in RPO index space.
    std::vector<int> idom(n_reach, -1);
    idom[0] = 0;
    const auto intersect = [&](int f1, int f2) -> int {
        while (f1 != f2) {
            while (f1 > f2) f1 = idom[f1];
            while (f2 > f1) f2 = idom[f2];
        }
        return f1;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t r = 1; r < n_reach; ++r) {
            const size_t b = rpo[r];
            int new_idom = -1;
            for (size_t p : pred[b]) {
                const int pr = rpo_num[p];
                if (pr < 0 || idom[pr] < 0) continue;
                new_idom = (new_idom < 0) ? pr : intersect(pr, new_idom);
            }
            if (new_idom >= 0 && idom[r] != new_idom) {
                idom[r] = new_idom;
                changed = true;
            }
        }
    }
    const auto dominates = [&](int a_rpo, int b_rpo) -> bool {
        if (a_rpo < 0 || b_rpo < 0) return false;
        int x = b_rpo;
        while (x > a_rpo) x = idom[x];
        return x == a_rpo;
    };

    // 3. Group natural back-edges (u -> h where h dom u, h > 0) by header h.
    std::vector<std::vector<size_t>> back_srcs(n);
    for (size_t r = 0; r < n_reach; ++r) {
        const size_t u = rpo[r];
        for (size_t h : succ[u]) {
            if (h > 0 && rpo_num[h] >= 0 && dominates(rpo_num[h], static_cast<int>(r))) {
                back_srcs[h].push_back(u);
            }
        }
    }

    // 4. Reverse BFS per header to build natural loop body and verify strict single-entry.
    std::vector<uint32_t> mark(n, 0);
    uint32_t epoch = 0;
    for (size_t h = 1; h < n; ++h) {
        if (back_srcs[h].empty()) continue;
        ++epoch;
        NaturalLoop nl;
        nl.header = h;
        mark[h] = epoch;
        nl.blocks.push_back(h);
        for (size_t u : back_srcs[h]) {
            if (mark[u] != epoch) {
                mark[u] = epoch;
                nl.blocks.push_back(u);
            }
        }
        for (size_t qi = 1; qi < nl.blocks.size(); ++qi) {
            const size_t v = nl.blocks[qi];
            for (size_t p : pred[v]) {
                if (rpo_num[p] < 0) continue;
                if (mark[p] != epoch) {
                    mark[p] = epoch;
                    nl.blocks.push_back(p);
                }
            }
        }
        // Strict single-entry verification: no reachable edge enters nl.blocks \ {h} from outside.
        bool single_entry = true;
        for (size_t bi : nl.blocks) {
            if (bi == h) continue;
            for (size_t p : pred[bi]) {
                if (rpo_num[p] >= 0 && mark[p] != epoch) {
                    single_entry = false;
                    break;
                }
            }
            if (!single_entry) break;
        }
        if (!single_entry) continue;
        for (size_t bi : nl.blocks) {
            ++depth[bi];
        }
        loops.push_back(std::move(nl));
    }
}
}  // namespace NxCpu::Aot::Cfg
