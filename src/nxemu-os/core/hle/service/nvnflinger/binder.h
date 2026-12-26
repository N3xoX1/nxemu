// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2014 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/include/binder/IBinder.h

#pragma once

#include <span>

#include <cstdint>

namespace Kernel {
class KReadableEvent;
} // namespace Kernel

namespace Service {
class HLERequestContext;
}

namespace Service::android {

class IBinder {
public:
    virtual ~IBinder() = default;
    virtual void Transact(uint32_t code, std::span<const uint8_t> parcel_data, std::span<uint8_t> parcel_reply,
                          uint32_t flags) = 0;
    virtual Kernel::KReadableEvent* GetNativeHandle(uint32_t type_id) = 0;
};

} // namespace Service::android
