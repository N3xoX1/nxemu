// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2012 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/include/gui/BufferItemConsumer.h

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <utility>

#include <cstdint>
#include "core/hle/service/nvnflinger/consumer_base.h"
#include "core/hle/service/nvnflinger/status.h"

namespace Service::android {

class BufferItem;

class BufferItemConsumer final : public ConsumerBase {
public:
    using FrameAvailable = std::function<void(const BufferItem&)>;

    explicit BufferItemConsumer(std::shared_ptr<BufferQueueConsumer> consumer,
                                FrameAvailable frame_available);
    Status AcquireBuffer(BufferItem* item, std::chrono::nanoseconds present_when,
                         bool wait_for_fence = true);
    bool PeekBuffer(BufferItem* item, std::size_t depth) const;
    std::pair<bool, bool> GetBufferQueueHints() const;
    Status ReleaseBufferIfNeeded(const BufferItem& item, bool& has_pending_buffer);
    Status ReleaseBuffer(const BufferItem& item, const Fence& release_fence);

private:
    void OnFrameAvailable(const BufferItem& item) override;

    const FrameAvailable frame_available;
};

} // namespace Service::android
