// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vulkan
{
// Startup only. Retain the first value solely while all observed inputs agree.
// Conflicts invalidate the whole key, independent of record order. Disk records
// remain distinct; normal gameplay can compile the actual environment later.
// Generated inputs (synthetic recipes) rank below recorded ones: a recorded input
// replaces them, and only inputs of the key's highest rank can conflict.
template <class Key, class Inputs>
class StartupPipelineVariants
{
public:
    StartupPipelineVariants()=default;
    // The order vector points into this map. A generated copy would retain
    // pointers to the original collector. This startup-local helper is immobile.
    StartupPipelineVariants(const StartupPipelineVariants&)=delete;
    StartupPipelineVariants& operator=(const StartupPipelineVariants&)=delete;
    StartupPipelineVariants(StartupPipelineVariants&&)=delete;
    StartupPipelineVariants& operator=(StartupPipelineVariants&&)=delete;
    struct Candidate
    {
        Inputs inputs;
        bool ambiguous{};
        bool withheld{};
        bool generated{};
    };
    template <class Equal>
    void Observe(const Key & key, Inputs inputs, Equal equal, bool generated = false)
    {
        const typename Map::iterator it = entries.find(key);
        if (it == entries.end())
        {
            const typename Map::iterator saved = entries.emplace(key, Candidate{std::move(inputs), false, false, generated}).first;
            // unordered_map may rehash, but references to node keys remain valid.
            try {order.push_back(&*saved);}
            catch(...) {entries.erase(saved);throw;}
            return;
        }
        Candidate & candidate = it->second;
        if (candidate.generated && !generated)
        {
            candidate.inputs = std::move(inputs);
            candidate.generated = false;
            candidate.ambiguous = false;
        }
        else if (candidate.generated == generated && !candidate.ambiguous && !equal(candidate.inputs, inputs))
            candidate.ambiguous = true;
    }
    void Withhold(const Key & key)
    {
        if (const typename Map::iterator it = entries.find(key); it != entries.end())
            it->second.withheld = true;
    }
    template <class F, class Rejected>
    size_t ConsumeSafe(F consume, Rejected reject)
    {
        // Detach the whole batch without copying keys. Callback exceptions
        // discard the interrupted batch; a later call never retries moved inputs.
        // Observations made by callbacks belong to the next batch.
        Map batch;
        batch.swap(entries);
        std::vector<typename Map::value_type*> pending;
        pending.swap(order);
        size_t rejected{};
        for (typename Map::value_type * entry : pending)
        {
            const Key & key = entry->first;
            Candidate & candidate = entry->second;
            if (candidate.ambiguous)
            {
                ++rejected;
                // A rejecter taking the inputs may still build the first one, checked on its first use.
                if constexpr (std::is_invocable_v<Rejected &, const Key &, Inputs &&, bool>)
                    reject(key, std::move(candidate.inputs), candidate.withheld);
                else
                    reject(key);
            }
            else if (!candidate.withheld)
            {
                // A consumer taking a third argument learns whether the inputs are generated.
                if constexpr (std::is_invocable_v<F &, const Key &, Inputs &&, bool>)
                    consume(key, std::move(candidate.inputs), candidate.generated);
                else
                    consume(key, std::move(candidate.inputs));
            }
        }
        return rejected;
    }

    template <class F>
    size_t ConsumeSafe(F consume)
    {
        return ConsumeSafe(std::move(consume), [](const Key &) {});
    }

private:
    using Map = std::unordered_map<Key, Candidate>;
    Map entries;
    // Keep stable pointers to hash-table nodes: no key copies, no extra
    // hash lookups and no dependence on unordered_map iteration order.
    std::vector<typename Map::value_type*> order;
};
} // namespace Vulkan
