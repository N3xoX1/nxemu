// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdio>
#include <random>

#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/surface.h"
#include "yuzu_video_core/texture_cache/reinterpret_copies.h"

VideoSettings videoSettings{};

namespace {
using namespace VideoCommon;
using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::PixelFormat;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        std::printf("FAILED: %s\n", what);
    }
}

ImageInfo MakeInfo(PixelFormat format, Extent3D size, int32_t levels, int32_t layers) {
    ImageInfo info;
    info.format = format;
    info.size = size;
    info.resources = {.levels = levels, .layers = layers};
    return info;
}

ImageCopy MakeCopy(Offset3D src, Offset3D dst, Extent3D extent, int32_t layers = 1) {
    return ImageCopy{
        .src_subresource = {.base_level = 0, .base_layer = 0, .num_layers = layers},
        .dst_subresource = {.base_level = 0, .base_layer = 0, .num_layers = layers},
        .src_offset = src,
        .dst_offset = dst,
        .extent = extent,
    };
}

ReinterpretCopies Make(const ImageInfo& dst, const ImageInfo& src, const ImageCopy& copy) {
    return MakeReinterpretCopies(dst, dst.size, src, src.size, std::span{&copy, 1});
}

void KnownCases() {
    // 64 texels of 4 bytes become 32 texels of 8 bytes
    const ImageInfo narrow = MakeInfo(PixelFormat::A8B8G8R8_UNORM, {64, 16, 1}, 1, 1);
    const ImageInfo wide = MakeInfo(PixelFormat::R16G16B16A16_FLOAT, {64, 16, 1}, 1, 1);
    const ReinterpretCopies clamped = Make(wide, narrow, MakeCopy({}, {}, {64, 32, 1}));
    Check(clamped.size() == 1 && clamped[0].extent == Extent3D{32, 16, 1},
          "the source bounds the width, both images bound the height");

    const ReinterpretCopies moved = Make(wide, narrow, MakeCopy({8, 0, 0}, {2, 0, 0}, {4, 4, 1}));
    Check(moved.size() == 1 && moved[0].src_offset.x == 4 && moved[0].dst_offset.x == 2,
          "the source offset counts destination texels");

    Check(Make(wide, narrow, MakeCopy({1, 0, 0}, {}, {4, 4, 1})).empty(),
          "a source offset inside a destination texel is refused");
    Check(Make(wide, narrow, MakeCopy({64, 0, 0}, {}, {4, 4, 1})).empty(),
          "a copy that starts outside is refused");

    // One texel of 8 bytes cannot come from half a destination texel of 4 bytes
    const ReinterpretCopies odd = Make(narrow, wide, MakeCopy({}, {}, {5, 1, 1}));
    Check(odd.size() == 1 && odd[0].extent.width == 4, "a row ends on a whole source texel");

    ImageCopy bad_level = MakeCopy({}, {}, {4, 4, 1});
    bad_level.src_subresource.base_level = 1;
    Check(Make(wide, narrow, bad_level).empty(), "a missing level is refused");
}

void RandomCopies() {
    constexpr std::array FORMATS{
        PixelFormat::R8_UNORM,           PixelFormat::R16_UNORM,
        PixelFormat::A8B8G8R8_UNORM,     PixelFormat::R16G16B16A16_FLOAT,
        PixelFormat::R32G32B32A32_FLOAT,
    };
    std::mt19937 rng{42};
    const auto pick = [&rng](int first, int last) {
        return std::uniform_int_distribution<int>{first, last}(rng);
    };
    int made = 0;
    for (int round = 0; round < 200000; ++round) {
        const auto info = [&] {
            return MakeInfo(FORMATS[pick(0, 4)],
                            {static_cast<uint32_t>(pick(1, 40)), static_cast<uint32_t>(pick(1, 12)),
                             static_cast<uint32_t>(pick(1, 3))},
                            pick(1, 3), pick(1, 4));
        };
        const ImageInfo src = info();
        const ImageInfo dst = info();
        // Most copies start inside both images, and some anywhere
        const int before = pick(0, 7) == 0 ? -1 : 0;
        const int after = -before;
        const auto offset = [&](const ImageInfo& image) {
            return Offset3D{pick(before, static_cast<int>(image.size.width) / 2 + after),
                            pick(before, static_cast<int>(image.size.height) / 2 + after),
                            pick(before, static_cast<int>(image.size.depth) / 2 + after)};
        };
        const auto subresource = [&](const ImageInfo& image) {
            return SubresourceLayers{pick(before, image.resources.levels - 1 + after),
                                     pick(before, image.resources.layers - 1 + after),
                                     pick(1 + before, 5)};
        };
        ImageCopy copy = MakeCopy(offset(src), offset(dst),
                                  {static_cast<uint32_t>(pick(0, 50)), static_cast<uint32_t>(pick(0, 14)),
                                   static_cast<uint32_t>(pick(0, 4))});
        copy.src_subresource = subresource(src);
        copy.dst_subresource = subresource(dst);
        const ReinterpretCopies result = Make(dst, src, copy);
        if (result.empty()) {
            continue;
        }
        ++made;
        const ImageCopy& out = result[0];
        const uint64_t src_bytes = BytesPerBlock(src.format);
        const uint64_t dst_bytes = BytesPerBlock(dst.format);
        const auto mip = [](uint32_t size, int32_t level) { return std::max(size >> level, 1U); };
        const uint64_t row_begin = uint64_t(out.src_offset.x) * dst_bytes;
        const uint64_t row = uint64_t(out.extent.width) * dst_bytes;
        Check(row_begin == uint64_t(copy.src_offset.x) * src_bytes, "the first byte is the one asked");
        Check(row % src_bytes == 0, "a row holds whole source texels");
        Check(row_begin + row <= mip(src.size.width, copy.src_subresource.base_level) * src_bytes,
              "reads stay in the source row");
        Check(out.dst_offset.x + out.extent.width <=
                  mip(dst.size.width, copy.dst_subresource.base_level),
              "writes stay in the destination row");
        Check(out.src_offset.y + out.extent.height <=
                      mip(src.size.height, copy.src_subresource.base_level) &&
                  out.dst_offset.y + out.extent.height <=
                      mip(dst.size.height, copy.dst_subresource.base_level),
              "rows stay in both images");
        Check(out.src_subresource.num_layers == out.dst_subresource.num_layers &&
                  out.src_subresource.base_layer + out.src_subresource.num_layers <=
                      src.resources.layers &&
                  out.dst_subresource.base_layer + out.dst_subresource.num_layers <=
                      dst.resources.layers,
              "layers stay in both images");
        Check(out.extent.width <= copy.extent.width && out.extent.height <= copy.extent.height &&
                  out.extent.depth <= copy.extent.depth,
              "a copy never grows");
        if (failures > 10) {
            return;
        }
    }
    Check(made > 10000, "enough random copies are possible");
}
} // Anonymous namespace

int main() {
    KnownCases();
    RandomCopies();
    if (failures == 0) {
        std::puts("reinterpret copies: ok");
    }
    return failures == 0 ? 0 : 1;
}
