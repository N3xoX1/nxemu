// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yuzu_shader_recompiler/frontend/ir/value.h"

namespace Shader::IR {

/// The search goes on from what `resolve` returns for each operand.
template <typename Pred, typename Resolve = std::identity>
auto BreadthFirstSearch(Value value, Pred&& pred, Resolve&& resolve = {})
    -> std::invoke_result_t<Pred, const Inst*> {
    value = resolve(value);
    if (value.IsImmediate()) {
        // Nothing to do with immediates
        return std::nullopt;
    }
    // Breadth-first search visiting the right most arguments first
    // Small vector has been determined from shaders in Super Smash Bros. Ultimate
    boost::container::small_vector<const Inst*, 16> visited;
    // Most searches are tiny: avoid a hash allocation until a shader produces
    // enough nodes that repeated linear scans become quadratic.
    std::unique_ptr<std::unordered_set<const Inst*>> large_visited;
    const auto mark_visited = [&](const Inst* inst) {
        if (large_visited) {
            return large_visited->insert(inst).second;
        }
        if (std::ranges::find(visited, inst) != visited.end()) {
            return false;
        }
        visited.push_back(inst);
        if (visited.size() > 64) {
            large_visited = std::make_unique<std::unordered_set<const Inst*>>();
            large_visited->reserve(visited.size() * 2);
            large_visited->insert(visited.begin(), visited.end());
        }
        return true;
    };
    boost::container::small_vector<const Inst*, 32> queue;
    const Inst* const root = value.InstRecursive();
    mark_visited(root);
    queue.push_back(root);

    size_t head{0};
    while (head < queue.size()) {
        // Pop one instruction from the queue
        const Inst* const inst{queue[head++]};
        if (const std::optional result = pred(inst)) {
            // This is the instruction we were looking for
            return result;
        }
        // Visit the right most arguments first
        for (size_t arg = inst->NumArgs(); arg--;) {
            const Value arg_value{resolve(inst->Arg(arg))};
            if (arg_value.IsImmediate()) {
                continue;
            }
            // Queue instruction if it hasn't been visited
            const Inst* const arg_inst{arg_value.InstRecursive()};
            if (mark_visited(arg_inst)) {
                queue.push_back(arg_inst);
            }
        }
    }
    // SSA tree has been traversed and the result hasn't been found
    return std::nullopt;
}

/// BreadthFirstSearch for many searches with the same predicate over instructions that do not
/// change. `exhausted` holds the instructions no match can be reached from, so later searches
/// skip what failed ones walked.
template <typename Pred, typename Resolve = std::identity>
auto BreadthFirstSearchPruned(Value value, Pred&& pred, std::unordered_set<const Inst*>& exhausted,
                              Resolve&& resolve = {}) -> std::invoke_result_t<Pred, const Inst*> {
    std::vector<const Inst*> visited;
    const std::invoke_result_t<Pred, const Inst*> result{BreadthFirstSearch(
        value,
        [&](const Inst* inst) {
            visited.push_back(inst);
            return pred(inst);
        },
        [&](const Value& operand) {
            const Value resolved{resolve(operand)};
            if (!resolved.IsImmediate() && exhausted.contains(resolved.InstRecursive())) {
                return Value{uint32_t{0}};
            }
            return resolved;
        })};
    if (!result) {
        exhausted.insert(visited.begin(), visited.end());
    }
    return result;
}

} // namespace Shader::IR
