// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2010 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/include/gui/IGraphicBufferProducer.h

#pragma once

#include "core/hle/service/nvnflinger/ui/fence.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "common/math_util.h"
#include "core/hle/service/nvnflinger/window.h"

namespace Service::android {

class InputParcel;

#pragma pack(push, 1)
struct QueueBufferInput final {
    explicit QueueBufferInput(InputParcel& parcel);
    explicit QueueBufferInput() = default;

    void Deflate(int64_t* timestamp_, bool* is_auto_timestamp_, Common::Rectangle<int32_t>* crop_,
                 NativeWindowScalingMode* scaling_mode_, NativeWindowTransform* transform_,
                 uint32_t* sticky_transform_, bool* async_, int32_t* swap_interval_, Fence* fence_) const {
        *timestamp_ = timestamp;
        *is_auto_timestamp_ = static_cast<bool>(is_auto_timestamp);
        *crop_ = crop;
        *scaling_mode_ = scaling_mode;
        *transform_ = transform;
        *sticky_transform_ = sticky_transform;
        *async_ = static_cast<bool>(async);
        *swap_interval_ = swap_interval;
        *fence_ = fence;
    }

    int64_t timestamp{};
    int32_t is_auto_timestamp{};
    Common::Rectangle<int32_t> crop{};
    NativeWindowScalingMode scaling_mode{};
    NativeWindowTransform transform{};
    uint32_t sticky_transform{};
    int32_t async{};
    int32_t swap_interval{};
    Fence fence{};
};
#pragma pack(pop)
static_assert(sizeof(QueueBufferInput) == 84, "QueueBufferInput has wrong size");

struct QueueBufferOutput final {
    QueueBufferOutput();

    void Deflate(uint32_t* width_, uint32_t* height_, uint32_t* transform_hint_, uint32_t* num_pending_buffers_) const {
        *width_ = width;
        *height_ = height;
        *transform_hint_ = transform_hint;
        *num_pending_buffers_ = num_pending_buffers;
    }

    void Inflate(uint32_t width_, uint32_t height_, uint32_t transform_hint_, uint32_t num_pending_buffers_) {
        width = width_;
        height = height_;
        transform_hint = transform_hint_;
        num_pending_buffers = num_pending_buffers_;
    }

private:
    uint32_t width{};
    uint32_t height{};
    uint32_t transform_hint{};
    uint32_t num_pending_buffers{};
};
static_assert(sizeof(QueueBufferOutput) == 16, "QueueBufferOutput has wrong size");

} // namespace Service::android
