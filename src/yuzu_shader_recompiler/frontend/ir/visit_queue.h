// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <unordered_set>

#include <boost/container/small_vector.hpp>

namespace Shader::IR {

// The prefix before cursor has already been processed but still participates
// in deduplication. Keep the FIFO in discovery order even after promotion.
template <class Node>
class VisitQueue {
public:
    void Push(const Node* node) {
        if (index) {
            if (!index->insert(node).second) {
                return;
            }
        } else if (std::find(nodes.begin(), nodes.end(), node) != nodes.end()) {
            return;
        }
        nodes.push_back(node);
        if (nodes.size() == 65) {
            index = std::make_unique<Index>();
            index->reserve(nodes.size() * 2);
            index->insert(nodes.begin(), nodes.end());
        }
    }

    bool Empty() const noexcept {
        return cursor == nodes.size();
    }

    const Node* Pop() noexcept {
        return nodes[cursor++];
    }

private:
    using Index = std::unordered_set<const Node*>;
    boost::container::small_vector<const Node*, 16> nodes;
    size_t cursor{};
    std::unique_ptr<Index> index;
};

} // namespace Shader::IR
