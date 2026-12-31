// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2007 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/include/ui/GraphicBuffer.h

#pragma once

#include <memory>

#include "core/hle/service/nvdrv/nvdata.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace Service::Nvidia::NvCore {
class NvMap;
} // namespace Service::Nvidia::NvCore

namespace Service::android {

struct NvGraphicBuffer {
    constexpr NvGraphicBuffer() = default;

    constexpr NvGraphicBuffer(uint32_t width_, uint32_t height_, PixelFormat format_, uint32_t usage_)
        : width{static_cast<int32_t>(width_)}, height{static_cast<int32_t>(height_)}, format{format_},
          usage{static_cast<int32_t>(usage_)} {}

    constexpr uint32_t Width() const {
        return static_cast<uint32_t>(width);
    }

    constexpr uint32_t Height() const {
        return static_cast<uint32_t>(height);
    }

    constexpr uint32_t Stride() const {
        return static_cast<uint32_t>(stride);
    }

    constexpr uint32_t Usage() const {
        return static_cast<uint32_t>(usage);
    }

    constexpr PixelFormat Format() const {
        return format;
    }

    constexpr uint32_t BufferId() const {
        return buffer_id;
    }

    constexpr PixelFormat ExternalFormat() const {
        return external_format;
    }

    constexpr uint32_t Handle() const {
        return handle;
    }

    constexpr uint32_t Offset() const {
        return offset;
    }

    constexpr bool NeedsReallocation(uint32_t width_, uint32_t height_, PixelFormat format_,
                                     uint32_t usage_) const {
        if (static_cast<int32_t>(width_) != width) {
            return true;
        }

        if (static_cast<int32_t>(height_) != height) {
            return true;
        }

        if (format_ != format) {
            return true;
        }

        if ((static_cast<uint32_t>(usage) & usage_) != usage_) {
            return true;
        }

        return false;
    }

    uint32_t magic{};
    int32_t width{};
    int32_t height{};
    int32_t stride{};
    PixelFormat format{};
    int32_t usage{};
    INSERT_PADDING_WORDS(1);
    uint32_t index{};
    INSERT_PADDING_WORDS(3);
    uint32_t buffer_id{};
    INSERT_PADDING_WORDS(6);
    PixelFormat external_format{};
    INSERT_PADDING_WORDS(10);
    uint32_t handle{};
    uint32_t offset{};
    INSERT_PADDING_WORDS(60);
};
static_assert(sizeof(NvGraphicBuffer) == 0x16C, "NvGraphicBuffer has wrong size");

class GraphicBuffer final : public NvGraphicBuffer {
public:
    explicit GraphicBuffer(uint32_t width, uint32_t height, PixelFormat format, uint32_t usage);
    explicit GraphicBuffer(Service::Nvidia::NvCore::NvMap& nvmap,
                           std::shared_ptr<NvGraphicBuffer> buffer);
    ~GraphicBuffer();

    /// One that a state holds: its use of the handle is already counted. The map is null when it
    /// uses none.
    static std::shared_ptr<GraphicBuffer> Loaded(Service::Nvidia::NvCore::NvMap* nvmap,
                                                 const NvGraphicBuffer& content);

    bool UsesHandle() const {
        return m_nvmap != nullptr;
    }

private:
    explicit GraphicBuffer(const NvGraphicBuffer& content) : NvGraphicBuffer(content) {}

    Service::Nvidia::NvCore::NvMap* m_nvmap{};
};

} // namespace Service::android
