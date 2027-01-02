// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2014 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/include/gui/BufferQueueProducer.h

#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

#include "core/hle/service/nvdrv/nvdata.h"
#include "yuzu_common/common_funcs.h"
#include "core/hle/service/nvnflinger/binder.h"
#include "core/hle/service/nvnflinger/buffer_queue_defs.h"
#include "core/hle/service/nvnflinger/buffer_slot.h"
#include "core/hle/service/nvnflinger/graphic_buffer_producer.h"
#include "core/hle/service/nvnflinger/status.h"
#include "core/hle/service/nvnflinger/window.h"

namespace SaveState {
class Archive;
}

namespace Kernel {
class KernelCore;
class KEvent;
class KReadableEvent;
} // namespace Kernel

namespace Service::KernelHelpers {
class ServiceContext;
} // namespace Service::KernelHelpers

namespace Service::Nvidia::NvCore {
class NvMap;
} // namespace Service::Nvidia::NvCore

namespace Service::android {

class BufferQueueCore;
class IProducerListener;
struct NvGraphicBuffer;

class BufferQueueProducer final : public IBinder {
public:
    explicit BufferQueueProducer(Service::KernelHelpers::ServiceContext& service_context_,
                                 std::shared_ptr<BufferQueueCore> buffer_queue_core_,
                                 Service::Nvidia::NvCore::NvMap& nvmap_);
    ~BufferQueueProducer() override;

    void Transact(uint32_t code, std::span<const uint8_t> parcel_data, std::span<uint8_t> parcel_reply,
                  uint32_t flags) override;

    Kernel::KReadableEvent* GetNativeHandle(uint32_t type_id) override;

    void Serialize(SaveState::Archive& ar);
    /// Called with the swap interval of each buffer that the producer has queued. To be set before it
    /// is used.
    void SetQueuedCallback(std::function<void(int32_t)> callback) {
        queued_callback = std::move(callback);
    }

public:
    Status RequestBuffer(int32_t slot, std::shared_ptr<GraphicBuffer>* buf);
    Status SetBufferCount(int32_t buffer_count);
    Status DequeueBuffer(int32_t* out_slot, android::Fence* out_fence, bool async, uint32_t width,
                         uint32_t height, PixelFormat format, uint32_t usage);
    Status DetachBuffer(int32_t slot);
    Status DetachNextBuffer(std::shared_ptr<GraphicBuffer>* out_buffer, Fence* out_fence);
    Status AttachBuffer(int32_t* outSlot, const std::shared_ptr<GraphicBuffer>& buffer);
    Status QueueBuffer(int32_t slot, const QueueBufferInput& input, QueueBufferOutput* output);
    void CancelBuffer(int32_t slot, const Fence& fence);
    Status Query(NativeWindow what, int32_t* out_value);
    Status Connect(const std::shared_ptr<IProducerListener>& listener, NativeWindowApi api,
                   bool producer_controlled_by_app, QueueBufferOutput* output);

    Status Disconnect(NativeWindowApi api);
    Status SetPreallocatedBuffer(int32_t slot, const std::shared_ptr<NvGraphicBuffer>& buffer);

private:
    BufferQueueProducer(const BufferQueueProducer&) = delete;

    Status WaitForFreeSlotThenRelock(bool async, int32_t* found, Status* return_flags,
                                     std::unique_lock<std::mutex>& lk) const;

    Kernel::KEvent* buffer_wait_event{};
    Service::KernelHelpers::ServiceContext& service_context;

    std::shared_ptr<BufferQueueCore> core;
    BufferQueueDefs::SlotsType& slots;
    uint32_t sticky_transform{};
    std::mutex callback_mutex;
    int32_t next_callback_ticket{};
    int32_t current_callback_ticket{};
    std::condition_variable_any callback_condition;

    Service::Nvidia::NvCore::NvMap& nvmap;
    std::function<void(int32_t)> queued_callback;
};

} // namespace Service::android
