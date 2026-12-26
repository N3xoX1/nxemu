// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace Core::Memory {

// One global journal for the currently loaded cheat program. The caller must serialize
// access and restrict Read to stable, read-only executable mappings of the bound process.
class CheatCodeJournal {
public:
    static constexpr std::size_t MaxWords = 16384;
    static constexpr std::size_t MaxLayers = MaxWords * 4;
    struct Word {
        std::uintptr_t mapping{};
        uint32_t value{};
        uint64_t generation{};
    };
    struct RestoreResult {
        std::size_t restored{};
        std::size_t skipped{};
    };

    // Read(address) -> optional<Word>; Write(address, expected, replacement) -> bool.
    // Record complete aligned instructions, even for byte/halfword writes. Preflight
    // all affected words before changing memory and keep the first original value.
    template <typename Read, typename Write>
    bool Apply(uint64_t address, const void* data, uint64_t size, Read&& read, Write&& write, uint32_t owner = 0) {
        if (size == 0 || size > 8 || size - 1 > std::numeric_limits<uint64_t>::max() - address) {
            return false;
        }
        struct Pending {
            uint64_t address{};
            Word before{};
            uint32_t after{};
            uint8_t offset{};
            uint8_t size{};
            bool fresh{};
            bool new_layer{};
        };
        std::array<Pending, 3> pending{};
        std::size_t count = 0;
        std::size_t fresh = 0;
        std::size_t new_layers = 0;
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        for (uint64_t consumed = 0; consumed < size;) {
            const uint64_t current = address + consumed;
            const uint64_t aligned = current & ~uint64_t{3};
            const std::optional<Word> before = read(aligned);
            if (!before) {
                return false;
            }
            const std::map<uint64_t, Entry>::iterator it = words.find(aligned);
            if (it != words.end() && (it->second.tainted || it->second.mapping != before->mapping ||
                                      it->second.generation != before->generation ||
                                      it->second.expected != before->value)) {
                // Another writer or a remap intervened. Do not overwrite or adopt its bytes.
                // Remember an observed conflict even if the bytes later happen to match.
                it->second.tainted = true;
                return false;
            }
            uint32_t after = before->value;
            const std::size_t offset = static_cast<std::size_t>(current - aligned);
            const uint64_t available = uint64_t{4} - offset;
            const uint64_t remaining = size - consumed;
            const uint64_t step = available < remaining ? available : remaining;
            std::memcpy(reinterpret_cast<uint8_t*>(&after) + offset, bytes + consumed, step);
            const bool is_fresh = it == words.end();
            if (!is_fresh || after != before->value) {
                const bool new_layer = is_fresh || FindLayer(it->second, owner) == it->second.layers.end();
                fresh += is_fresh;
                new_layers += new_layer;
                pending[count++] = {aligned, *before, after, static_cast<uint8_t>(offset),
                                    static_cast<uint8_t>(step), is_fresh, new_layer};
            }
            consumed += step;
        }
        if (fresh > MaxWords - words.size() || new_layers > MaxLayers - layer_count) {
            return false;
        }
        if (count == 0) {
            return true;
        }
        // Allocate journal nodes before touching guest code.
        for (std::size_t i = 0; i < count; ++i) {
            const Pending& p = pending[i];
            if (p.fresh) {
                words.emplace(p.address, Entry{p.before.mapping, p.before.value, p.before.value,
                                               p.before.generation, false, {}});
            }
            if (p.new_layer) {
                words.at(p.address).layers.push_back({owner, {}, {}});
                ++layer_count;
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            const Pending& p = pending[i];
            if (p.before.value != p.after && !write(p.address, p.before.value, p.after)) {
                if (!p.fresh) {
                    words.at(p.address).tainted = true;
                }
                // Compare-and-swap did not change this word or any later word.
                for (std::size_t j = i; j < count; ++j) {
                    const Pending& remaining = pending[j];
                    if (remaining.fresh) {
                        words.erase(remaining.address);
                        --layer_count;
                    } else if (remaining.new_layer) {
                        words.at(remaining.address).layers.pop_back();
                        --layer_count;
                    }
                }
                return false;
            }
            Entry& entry = words.at(p.address);
            entry.expected = p.after;
            Layer& layer = *FindLayer(entry, owner);
            const uint64_t stamp = ++write_order;
            std::array<uint8_t, 4> bytes_after{};
            std::memcpy(bytes_after.data(), &p.after, sizeof(p.after));
            for (size_t byte = p.offset; byte < p.offset + p.size; ++byte) {
                layer.bytes[byte] = bytes_after[byte];
                layer.order[byte] = stamp;
            }
        }
        return true;
    }

    template <typename Read, typename Write>
    RestoreResult Restore(Read&& read, Write&& write) {
        return RestoreOwners([](uint32_t) { return true; }, std::forward<Read>(read),
                             std::forward<Write>(write));
    }

    // Replay the latest retained value for each byte. This preserves an enabled
    // cheat's last write even if its key or memory condition is now false.
    template <typename Remove, typename Read, typename Write>
    RestoreResult RestoreOwners(Remove&& remove, Read&& read, Write&& write) {
        RestoreResult result{};
        for (std::map<uint64_t, Entry>::iterator it = words.begin(); it != words.end();) {
            const uint64_t address = it->first;
            Entry& entry = it->second;
            if (std::none_of(entry.layers.begin(), entry.layers.end(),
                             [&](const Layer& layer) { return remove(layer.owner); })) {
                ++it;
                continue;
            }

            std::array<uint8_t, 4> bytes{};
            std::array<uint64_t, 4> latest{};
            std::memcpy(bytes.data(), &entry.original, sizeof(entry.original));
            const size_t old_count = entry.layers.size();
            std::erase_if(entry.layers, [&](const Layer& layer) { return remove(layer.owner); });
            layer_count -= old_count - entry.layers.size();
            for (const Layer& layer : entry.layers) {
                for (size_t byte = 0; byte < bytes.size(); ++byte) {
                    if (layer.order[byte] > latest[byte]) {
                        latest[byte] = layer.order[byte];
                        bytes[byte] = layer.bytes[byte];
                    }
                }
            }
            uint32_t replacement{};
            std::memcpy(&replacement, bytes.data(), sizeof(replacement));
            const std::optional<Word> current = read(address);
            if (entry.tainted || !current || current->mapping != entry.mapping ||
                current->generation != entry.generation || current->value != entry.expected ||
                (replacement != entry.expected && !write(address, entry.expected, replacement))) {
                ++result.skipped;
                layer_count -= entry.layers.size();
                it = words.erase(it); // Never retry using stale mappings or data.
                continue;
            }
            ++result.restored;
            entry.expected = replacement;
            it = entry.layers.empty() ? words.erase(it) : std::next(it);
        }
        return result;
    }

    void Discard() {
        words.clear();
        layer_count = 0;
        write_order = 0;
    }
    bool Empty() const { return words.empty(); }

private:
    struct Layer {
        uint32_t owner;
        std::array<uint8_t, 4> bytes;
        std::array<uint64_t, 4> order;
    };
    struct Entry {
        std::uintptr_t mapping;
        uint32_t original;
        uint32_t expected;
        uint64_t generation;
        bool tainted;
        std::vector<Layer> layers;
    };
    static std::vector<Layer>::iterator FindLayer(Entry& entry, uint32_t owner) {
        return std::find_if(entry.layers.begin(), entry.layers.end(),
                            [owner](const Layer& layer) { return layer.owner == owner; });
    }

    std::map<uint64_t, Entry> words;
    size_t layer_count{};
    uint64_t write_order{};
};

} // namespace Core::Memory
