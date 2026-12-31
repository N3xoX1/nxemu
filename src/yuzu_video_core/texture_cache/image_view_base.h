// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/types.h"

namespace VideoCommon {

using VideoCore::Surface::PixelFormat;

struct ImageViewInfo;
struct ImageInfo;

struct NullImageViewParams {};

enum class ImageViewFlagBits : uint16_t {
    PreemtiveDownload = 1 << 0,
    Strong = 1 << 1,
    Slice = 1 << 2,
};
DECLARE_ENUM_FLAG_OPERATORS(ImageViewFlagBits)

struct ImageViewBase {
    explicit ImageViewBase(const ImageViewInfo& info, const ImageInfo& image_info, ImageId image_id,
                           GPUVAddr addr);
    explicit ImageViewBase(const ImageInfo& info, const ImageViewInfo& view_info, GPUVAddr addr);
    explicit ImageViewBase(const NullImageViewParams&);

    [[nodiscard]] bool IsBuffer() const noexcept {
        return type == ImageViewType::Buffer;
    }

    [[nodiscard]] bool SupportsAnisotropy() const noexcept;

    ImageId image_id{};
    GPUVAddr gpu_addr = 0;
    PixelFormat format{};
    ImageViewType type{};
    SubresourceRange range;
    Extent3D size{0, 0, 0};
    ImageViewFlagBits flags{};
    bool is_integer{}; ///< Whether format holds integers, which cannot be filtered

    uint64_t invalidation_tick = 0;
    uint64_t modification_tick = 0;
    /// Number no other view has. A new view can get the ID and the host handle of a deleted one.
    uint64_t serial = NextSerial();

private:
    static uint64_t NextSerial() noexcept {
        static std::atomic<uint64_t> last_serial{};
        return last_serial.fetch_add(1, std::memory_order_relaxed) + 1;
    }
};

} // namespace VideoCommon
