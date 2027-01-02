// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2014 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/include/gui/BufferQueueConsumer.h

#pragma once

#include <chrono>
#include <memory>
#include <utility>

#include <cstdint>
#include "core/hle/service/nvnflinger/binder.h"
#include "core/hle/service/nvnflinger/buffer_queue_defs.h"
#include "core/hle/service/nvnflinger/status.h"

namespace Service::android {

class BufferItem;
class BufferQueueCore;
class IConsumerListener;

class BufferQueueConsumer final : public IBinder {
public:
    explicit BufferQueueConsumer(std::shared_ptr<BufferQueueCore> core_);
    ~BufferQueueConsumer() override;

    Status AcquireBuffer(BufferItem* out_buffer, std::chrono::nanoseconds expected_present);
    /// Copies the last of the next `depth` buffers without acquiring it
    bool PeekBuffer(BufferItem* out_buffer, std::size_t depth) const;
    std::pair<bool, bool> GetBufferQueueHints() const;
    Status ReleaseBufferIfNeeded(int32_t slot, uint64_t frame_number, const Fence& release_fence,
                                bool& has_pending_buffer);
    Status ReleaseBuffer(int32_t slot, uint64_t frame_number, const Fence& release_fence);
    Status Connect(std::shared_ptr<IConsumerListener> consumer_listener, bool controlled_by_app);
    Status Disconnect();
    Status GetReleasedBuffers(uint64_t* out_slot_mask);

    void Transact(uint32_t code, std::span<const uint8_t> parcel_data, std::span<uint8_t> parcel_reply,
                  uint32_t flags) override;

    Kernel::KReadableEvent* GetNativeHandle(uint32_t type_id) override;

    BufferQueueCore& GetCore() const {
        return *core;
    }

private:
    Status ReleaseBufferImpl(int32_t slot, uint64_t frame_number, const Fence& release_fence,
                             bool* has_pending_buffer);

    std::shared_ptr<BufferQueueCore> core;
    BufferQueueDefs::SlotsType& slots;
};

} // namespace Service::android
