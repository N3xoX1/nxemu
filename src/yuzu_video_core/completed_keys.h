// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

namespace VideoCommon {

/// Keys of the pipelines that workers finished, for the GPU thread to put in its cache. Looking for
/// them costs one load while there are none.
template <typename Key>
class CompletedKeys {
public:
    void Push(const Key& key) {
        std::scoped_lock lock{mutex};
        keys.push_back(key);
        any.store(true, std::memory_order_release);
    }

    [[nodiscard]] std::vector<Key> Take() {
        std::vector<Key> taken;
        if (any.load(std::memory_order_acquire)) {
            std::scoped_lock lock{mutex};
            taken.swap(keys);
            any.store(false, std::memory_order_release);
        }
        return taken;
    }

private:
    std::mutex mutex;
    std::vector<Key> keys;
    std::atomic<bool> any{};
};

} // namespace VideoCommon
