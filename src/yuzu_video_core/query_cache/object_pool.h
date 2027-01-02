// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include "common/spin_lock.h"

namespace VideoCommon {

/// Objects made by one thread and given back by another, thousands of times per frame: their
/// storage is kept instead of going through the heap each time
template <typename T>
class ObjectPool {
public:
    /// The object stays where it is until it is released
    [[nodiscard]] T* Acquire(T&& value) {
        std::scoped_lock lock{guard};
        if (free_objects.empty()) {
            return &objects.emplace_back(std::move(value));
        }
        T* const object = free_objects.back();
        free_objects.pop_back();
        *object = std::move(value);
        return object;
    }

    void Release(T* object) {
        // What the object holds ends here, not when its storage is used again
        *object = T{};
        std::scoped_lock lock{guard};
        free_objects.push_back(object);
    }

private:
    // Held for a few instructions
    Common::SpinLock guard;
    std::deque<T> objects;
    std::vector<T*> free_objects;
};

} // namespace VideoCommon
