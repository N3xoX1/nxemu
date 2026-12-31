// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <compare>

#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "yuzu_video_core/ir/buffer_access.h"
#include "yuzu_video_core/slot_vector.h"

namespace VideoCommon {

constexpr size_t NUM_RT = 8;
// The TIC mip level field is four bits and encodes up to 16 levels.
constexpr size_t MAX_MIP_LEVELS = 16;

constexpr Common::SlotId CORRUPT_ID{0xfffffffe};

using ImageId = Common::SlotId;
using ImageMapId = Common::SlotId;
using ImageViewId = Common::SlotId;
using ImageAllocId = Common::SlotId;
using SamplerId = Common::SlotId;
using FramebufferId = Common::SlotId;

/// Fake image ID for null image views
constexpr ImageId NULL_IMAGE_ID{0};
/// Image view ID for null descriptors
constexpr ImageViewId NULL_IMAGE_VIEW_ID{0};
/// Sampler ID for bugged sampler ids
constexpr SamplerId NULL_SAMPLER_ID{0};

enum class ImageType : uint32_t {
    e1D,
    e2D,
    e3D,
    Linear,
    Buffer,
};

enum class ImageViewType : uint32_t {
    e1D,
    e2D,
    Cube,
    e3D,
    e1DArray,
    e2DArray,
    CubeArray,
    Rect,
    Buffer,
};

enum class RelaxedOptions : uint32_t {
    Size = 1 << 0,
    Format = 1 << 1,
    Samples = 1 << 2,
    ForceBrokenViews = 1 << 3,
    Newest = 1 << 4, ///< Of several matches take the one written last, not the first one
};
DECLARE_ENUM_FLAG_OPERATORS(RelaxedOptions)

struct Offset2D {
    constexpr std::strong_ordering operator<=>(const Offset2D&) const noexcept = default;

    int32_t x;
    int32_t y;
};

struct Offset3D {
    constexpr std::strong_ordering operator<=>(const Offset3D&) const noexcept = default;

    int32_t x;
    int32_t y;
    int32_t z;
};

struct Region2D {
    constexpr std::strong_ordering operator<=>(const Region2D&) const noexcept = default;

    Offset2D start;
    Offset2D end;
};

struct Extent2D {
    constexpr std::strong_ordering operator<=>(const Extent2D&) const noexcept = default;

    uint32_t width;
    uint32_t height;
};

struct Extent3D {
    constexpr std::strong_ordering operator<=>(const Extent3D&) const noexcept = default;

    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct SubresourceLayers {
    int32_t base_level = 0;
    int32_t base_layer = 0;
    int32_t num_layers = 1;
};

struct SubresourceBase {
    constexpr std::strong_ordering operator<=>(const SubresourceBase&) const noexcept = default;

    int32_t level = 0;
    int32_t layer = 0;
};

struct SubresourceExtent {
    constexpr std::strong_ordering operator<=>(const SubresourceExtent&) const noexcept = default;

    int32_t levels = 1;
    int32_t layers = 1;
};

struct SubresourceRange {
    constexpr std::strong_ordering operator<=>(const SubresourceRange&) const noexcept = default;

    SubresourceBase base;
    SubresourceExtent extent;
};

struct ImageCopy {
    SubresourceLayers src_subresource;
    SubresourceLayers dst_subresource;
    Offset3D src_offset;
    Offset3D dst_offset;
    Extent3D extent;
};

struct BufferImageCopy {
    size_t buffer_offset;
    size_t buffer_size;
    uint32_t buffer_row_length;
    uint32_t buffer_image_height;
    SubresourceLayers image_subresource;
    Offset3D image_offset;
    Extent3D image_extent;
};

using IR::BufferCopy;

struct SwizzleParameters {
    Extent3D num_tiles;
    Extent3D block;
    size_t buffer_offset;
    int32_t level;
};

} // namespace VideoCommon
