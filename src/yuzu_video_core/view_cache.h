// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

namespace VideoCommon {

// Views are appended and invalidated together. Preserve insertion order (and
// the parallel image ID array) while indexing large sets by one-based slot.
// A view used directly as its own key must compare all fields for equality.
// For a handful of views, avoid both the allocation and the hash entirely.
template <class View>
class ViewCache {
public:
    template <class Key>
    [[nodiscard]] size_t Find(const Key& key) const noexcept {
        if (views.size() <= LinearLimit) {
            if constexpr (std::is_same_v<Key, View> &&
                          std::has_unique_object_representations_v<Key>) {
                const typename std::vector<View>::const_iterator it = std::find_if(views.begin(), views.end(), [&](const View& v) {
                    return std::memcmp(&v, &key, sizeof(Key)) == 0;
                });
                return it - views.begin();
            } else {
                return std::find(views.begin(), views.end(), key) - views.begin();
            }
        }
        const size_t mask = slots.size() - 1;
        size_t pos = key.Hash() & mask;
        while (const std::uint32_t slot = slots[pos]) {
            if (views[slot - 1] == key) {
                return slot - 1;
            }
            pos = (pos + 1) & mask;
        }
        return views.size();
    }

    const View& Add(View view) {
        const size_t index = views.size();
        if (index >= LinearLimit && index >= slots.size() / 2) {
            slots.assign(index * 4, 0);
            for (size_t i = 0; i < index; ++i) {
                Index(i);
            }
        }
        views.push_back(std::move(view));
        if (!slots.empty()) {
            Index(index);
        }
        return views.back();
    }

    void Clear() {
        views.clear();
        slots.clear();
    }

    [[nodiscard]] size_t Size() const noexcept { return views.size(); }
    [[nodiscard]] const View& operator[](size_t i) const noexcept { return views[i]; }

private:
    void Index(size_t i) {
        const size_t mask = slots.size() - 1;
        size_t pos = views[i].Hash() & mask;
        while (slots[pos]) {
            pos = (pos + 1) & mask;
        }
        slots[pos] = static_cast<std::uint32_t>(i + 1);
    }

    static constexpr size_t LinearLimit = 8;
    std::vector<View> views;
    std::vector<std::uint32_t> slots;
};

} // namespace VideoCommon
