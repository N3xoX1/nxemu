// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <cstdint>

namespace Vulkan {

// Edges refer to the destination's immutable key for as long as they refer to
// the destination. An alias must retain its own key, even if SetSharedKey later
// changes which alias the destination recognizes directly.
template <typename Key, typename Pipeline>
class PipelineTransitions {
    static constexpr size_t LinearLimit = 16;
    struct Edge {
        const Key* key;
        Pipeline* target;
        std::unique_ptr<Key> alias;
        uint64_t prefix{};
        size_t next{};
    };

public:
    // Called after Find missed. Bucket links are one-based so zero means end.
    void Add(const Key& key, const Key& canonical, Pipeline* target) {
        std::unique_ptr<Key> alias = key == canonical ? nullptr : std::make_unique<Key>(key);
        const Key* stored = alias ? alias.get() : &canonical;
        const size_t count = edges.size() + 1;
        if (count > LinearLimit && count > heads.size()) {
            heads.resize(heads.empty() ? LinearLimit * 2 : heads.size() * 2);
            Reindex();
        }
        edges.push_back({stored, target, std::move(alias)});
        if (!heads.empty() && !Index(count - 1)) {
            full_hash = true;
            Reindex();
        }
    }

    Pipeline* Find(const Key& key, uint64_t*& prefix) noexcept {
        if (!heads.empty()) {
            return FindIndexed(key, prefix);
        }
        for (Edge& edge : edges) {
            if (*edge.key == key) {
                prefix = &edge.prefix;
                return edge.target;
            }
        }
        return nullptr;
    }

private:
    Pipeline* FindIndexed(const Key& key, uint64_t*& prefix) noexcept {
        for (size_t id = heads[Bucket(key)]; id; id = edges[id - 1].next) {
            Edge& edge = edges[id - 1];
            if (*edge.key == key) {
                prefix = &edge.prefix;
                return edge.target;
            }
        }
        return nullptr;
    }

    size_t Bucket(const Key& key) const noexcept {
        return (full_hash ? key.Hash() : key.ShaderHash()) & (heads.size() - 1);
    }

    // Most transitions differ in shader hashes alone. Switch to hashing
    // all state once four previous variants have the same shader signature.
    // Also bound the chain walk if unrelated signatures share a bucket.
    bool Index(size_t i) noexcept {
        size_t& head = heads[Bucket(*edges[i].key)];
        if (!full_hash && head) {
            const size_t signature = edges[i].key->ShaderHash();
            size_t variants = 0;
            size_t depth = 0;
            for (size_t id = head; id; id = edges[id - 1].next) {
                variants += edges[id - 1].key->ShaderHash() == signature;
                if (variants >= 4 || ++depth >= 12) {
                    return false;
                }
            }
        }
        edges[i].next = head;
        head = i + 1;
        return true;
    }

    void Reindex() noexcept {
        std::fill(heads.begin(), heads.end(), 0);
        for (size_t i = 0; i < edges.size(); ++i) {
            if (!Index(i)) {
                // Only possible on the first promotion from a linear list.
                full_hash = true;
                Reindex();
                return;
            }
        }
    }

    std::vector<Edge> edges;
    std::vector<size_t> heads;
    bool full_hash{};
};
} // namespace Vulkan
