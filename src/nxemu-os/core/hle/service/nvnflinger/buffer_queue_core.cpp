// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2014 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/libs/gui/BufferQueueCore.cpp

#include "common/asserts.h"
#include "module_common/log.h"

#include "core/hle/service/nvnflinger/buffer_queue_core.h"
#include "core/hle/service/nvnflinger/graphic_buffer_table.h"
#include "core/save_state/archive.h"

namespace Service::android {

BufferQueueCore::BufferQueueCore() = default;

BufferQueueCore::~BufferQueueCore() = default;

void BufferQueueCore::SignalDequeueCondition() {
    dequeue_possible.store(true);
    dequeue_condition.notify_all();
}

bool BufferQueueCore::WaitForDequeueCondition(std::unique_lock<std::mutex>& lk) {
    dequeue_condition.wait(lk, [&] { return dequeue_possible.load(); });
    dequeue_possible.store(false);

    return true;
}

int32_t BufferQueueCore::GetMinUndequeuedBufferCountLocked(bool async) const {
    // If DequeueBuffer is allowed to error out, we don't have to add an extra buffer.
    if (!use_async_buffer) {
        return 0;
    }

    if (dequeue_buffer_cannot_block || async) {
        return max_acquired_buffer_count + 1;
    }

    return max_acquired_buffer_count;
}

int32_t BufferQueueCore::GetMinMaxBufferCountLocked(bool async) const {
    return GetMinUndequeuedBufferCountLocked(async);
}

int32_t BufferQueueCore::GetMaxBufferCountLocked(bool async) const {
    const auto min_buffer_count = GetMinMaxBufferCountLocked(async);
    auto max_buffer_count = std::max(default_max_buffer_count, min_buffer_count);

    if (override_max_buffer_count != 0) {
        ASSERT(override_max_buffer_count >= min_buffer_count);
        return override_max_buffer_count;
    }

    // Any buffers that are dequeued by the producer or sitting in the queue waiting to be consumed
    // need to have their slots preserved.
    for (int32_t slot = max_buffer_count; slot < BufferQueueDefs::NUM_BUFFER_SLOTS; ++slot) {
        const auto state = slots[slot].buffer_state;
        if (state == BufferState::Queued || state == BufferState::Dequeued) {
            max_buffer_count = slot + 1;
        }
    }

    return max_buffer_count;
}

int32_t BufferQueueCore::GetPreallocatedBufferCountLocked() const {
    return static_cast<int32_t>(std::count_if(slots.begin(), slots.end(),
                                          [](const auto& slot) { return slot.is_preallocated; }));
}

void BufferQueueCore::FreeBufferLocked(int32_t slot) {
    LOG_DEBUG(Service_Nvnflinger, "slot {}", slot);

    slots[slot].graphic_buffer.reset();

    if (slots[slot].buffer_state == BufferState::Acquired) {
        slots[slot].needs_cleanup_on_release = true;
    }

    slots[slot].buffer_state = BufferState::Free;
    slots[slot].frame_number = UINT32_MAX;
    slots[slot].acquire_called = false;
    slots[slot].fence = Fence::NoFence();
}

void BufferQueueCore::FreeAllBuffersLocked() {
    buffer_has_been_queued = false;

    for (int32_t slot = 0; slot < BufferQueueDefs::NUM_BUFFER_SLOTS; ++slot) {
        FreeBufferLocked(slot);
    }
}

bool BufferQueueCore::StillTracking(const BufferItem& item) const {
    const BufferSlot& slot = slots[item.slot];

    return (slot.graphic_buffer != nullptr) && (item.graphic_buffer == slot.graphic_buffer);
}

void BufferQueueCore::WaitWhileAllocatingLocked() const {
    while (is_allocating) {
        is_allocating_condition.wait(mutex);
    }
}

void BufferItem::Serialize(SaveState::Archive& ar, GraphicBufferTable& buffers) {
    buffers.Serialize(graphic_buffer);
    ar(fence, crop.left, crop.top, crop.right, crop.bottom, transform, scaling_mode, timestamp,
       is_auto_timestamp, frame_number, slot, is_droppable, acquire_called,
       transform_to_display_inverse, swap_interval);
}

void BufferSlot::Serialize(SaveState::Archive& ar, GraphicBufferTable& buffers) {
    buffers.Serialize(graphic_buffer);
    ar(buffer_state, request_buffer_called, frame_number, fence, acquire_called,
       needs_cleanup_on_release, attached_by_consumer, is_preallocated);
}

void BufferQueueCore::Serialize(SaveState::Archive& ar, GraphicBufferTable& buffers) {
    std::scoped_lock lock{mutex};
    if (connected_producer_listener) {
        ar.Refuse("The game listens to its image queue");
    }
    for (BufferSlot& slot : slots) {
        slot.Serialize(ar, buffers);
    }
    queue.resize(ar.Count(queue.size()));
    for (BufferItem& item : queue) {
        item.Serialize(ar, buffers);
    }
    ar(is_abandoned, consumer_controlled_by_app, consumer_usage_bit, connected_api,
       has_queued_buffer, override_max_buffer_count, dequeue_possible, dequeue_buffer_cannot_block,
       default_buffer_format, default_width, default_height, default_max_buffer_count,
       buffer_has_been_queued, frame_counter, transform_hint);
}

} // namespace Service::android
