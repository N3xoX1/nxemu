// SPDX-FileCopyrightText: Copyright 2026 NXEmu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace VideoCommon {

/// Host buffers that the commands recorded since the last submission write. An upload moved ahead of
/// that work would be read or overwritten in the wrong order when its buffer is one of them.
template <typename Handle>
class WrittenBuffers {
public:
    void Mark(Handle buffer) {
        if (buffer == Handle{} || Contains(buffer)) {
            return;
        }
        if (buffers.size() == MAX_BUFFERS) {
            all = true;
            return;
        }
        buffers.push_back(buffer);
    }

    [[nodiscard]] bool Contains(Handle buffer) const noexcept {
        return all || std::ranges::find(buffers, buffer) != buffers.end();
    }

    [[nodiscard]] bool Empty() const noexcept {
        return !all && buffers.empty();
    }

    void Clear() noexcept {
        buffers.clear();
        all = false;
    }

private:
    /// Past this many buffers, searching them costs more than what reordering commands saves
    static constexpr std::size_t MAX_BUFFERS = 64;

    std::vector<Handle> buffers;
    bool all{};
};

} // namespace VideoCommon
