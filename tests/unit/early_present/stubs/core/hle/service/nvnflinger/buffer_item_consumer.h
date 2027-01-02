// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A queue of frames without the slots behind it.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include "core/hle/service/nvnflinger/buffer_item.h"
#include "core/hle/service/nvnflinger/status.h"
#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"

namespace Service::android {

class BufferItemConsumer {
public:
    Status AcquireBuffer(BufferItem* item, std::chrono::nanoseconds, bool) {
        if (queue.empty()) {
            return Status::NoBufferAvailable;
        }
        *item = queue.front();
        queue.pop_front();
        return Status::NoError;
    }
    bool PeekBuffer(BufferItem* item, std::size_t depth) const {
        if (peeks_left == 0) {
            // The game disconnected between two looks at the queue
            queue.clear();
        } else if (peeks_left > 0) {
            --peeks_left;
        }
        if (queue.empty()) {
            return false;
        }
        *item = queue[std::min(depth, queue.size()) - 1];
        return true;
    }
    std::pair<bool, bool> GetBufferQueueHints() const {
        return {!queue.empty(), false};
    }
    Status ReleaseBufferIfNeeded(const BufferItem&, bool& has_pending_buffer) {
        has_pending_buffer = !queue.empty();
        return has_pending_buffer ? Status::NoError : Status::WouldBlock;
    }
    Status ReleaseBuffer(const BufferItem&, const Fence&) {
        return Status::NoError;
    }
    void Abandon() {}

    mutable std::deque<BufferItem> queue;
    mutable int peeks_left = -1; ///< Until the queue is emptied, or -1
};

} // namespace Service::android
