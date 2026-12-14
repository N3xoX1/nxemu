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

// Iterative Kosaraju. Poll at DFS back-edge targets: every cycle has one,
// even with irreducible control flow. Block address order is irrelevant.
// The reverse traversal also marks all members for pin selection.
using Edges = std::vector<std::vector<size_t>>;
inline bool MarkLoops(const Edges& succ, const Edges& pred, std::vector<bool>& header,
                      std::vector<bool>& member) {
    const size_t n = succ.size();
    header.assign(n, false);
    member.assign(n, false);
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
            } else if (seen[v] == 1) {
                header[v] = true;
                cyclic = true;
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
        for (size_t u : stack) member[u] = stack.size() > 1 || header[u];
        stack.clear();
    }
    return cyclic;
}
}  // namespace NxCpu::Aot::Cfg
