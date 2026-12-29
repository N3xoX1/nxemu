// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/numeric_type_variants.h"

VideoSettings videoSettings{};

namespace {

using Shader::TextureNumericType;
using VideoCore::Surface::PixelFormat;

unsigned failures{};

void Check(bool condition, const char* message) {
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

void TestPixelFormatNumericType() {
    for (uint32_t i = 0; i < static_cast<uint32_t>(PixelFormat::Max); ++i) {
        const PixelFormat format = static_cast<PixelFormat>(i);
        const TextureNumericType expected =
            !VideoCore::Surface::IsPixelFormatInteger(format)
                ? TextureNumericType::Float
                : (VideoCore::Surface::IsPixelFormatSignedInteger(format)
                       ? TextureNumericType::SignedInt
                       : TextureNumericType::UnsignedInt);
        if (VideoCommon::PixelFormatNumericType(format) != expected) {
            ++failures;
            std::fprintf(stderr, "FAIL: PixelFormatNumericType mismatch for format %u\n", i);
        }
    }
}

void TestCollectNumericTypeBindings() {
    Shader::Info info{};
    info.texture_buffer_descriptors.push_back(Shader::TextureBufferDescriptor{
        .count = 1,
        .numeric_type_from_binding = false,
        .numeric_type = TextureNumericType::Float,
    });
    info.texture_buffer_descriptors.push_back(Shader::TextureBufferDescriptor{
        .count = 1,
        .numeric_type_from_binding = true,
        .numeric_type = TextureNumericType::UnsignedInt,
    });
    info.image_buffer_descriptors.push_back(Shader::ImageBufferDescriptor{
        .count = 2,
    });
    info.texture_descriptors.push_back(Shader::TextureDescriptor{
        .count = 4,
        .is_direct = true,
    });
    info.texture_descriptors.push_back(Shader::TextureDescriptor{
        .count = 1,
        .numeric_type_from_binding = true,
        .numeric_type = TextureNumericType::SignedInt,
    });
    info.image_descriptors.push_back(Shader::ImageDescriptor{
        .count = 1,
    });

    {
        boost::container::small_vector<VideoCommon::NumericTypeBinding, 4> bindings;
        uint32_t view_index{};
        VideoCommon::CollectNumericTypeBindings(info, true, view_index, bindings);
        Check(view_index == 6, "skip_direct advances view_index to 6");
        Check(bindings.size() == 2, "skip_direct collects 2 bindings");
        Check(bindings[0].view_index == 1 &&
                  bindings[0].expected == TextureNumericType::UnsignedInt,
              "skip_direct texture buffer binding at view 1");
        Check(bindings[1].view_index == 4 &&
                  bindings[1].expected == TextureNumericType::SignedInt,
              "skip_direct texture binding at view 4");
    }
    {
        boost::container::small_vector<VideoCommon::NumericTypeBinding, 4> bindings;
        uint32_t view_index{};
        VideoCommon::CollectNumericTypeBindings(info, false, view_index, bindings);
        Check(view_index == 10, "keep_direct advances view_index to 10");
        Check(bindings.size() == 2, "keep_direct collects 2 bindings");
        Check(bindings[0].view_index == 1 &&
                  bindings[0].expected == TextureNumericType::UnsignedInt,
              "keep_direct texture buffer binding at view 1");
        Check(bindings[1].view_index == 8 &&
                  bindings[1].expected == TextureNumericType::SignedInt,
              "keep_direct texture binding at view 8");
    }
}

struct FakePipeline {
    explicit FakePipeline(int id_) : id{id_} {}
    int id{};
};

void TestVariantCacheSwitching() {
    VideoCommon::NumericTypeVariantCache<FakePipeline> cache;
    cache.bindings.push_back({.view_index = 0, .expected = TextureNumericType::UnsignedInt});
    cache.bindings.push_back({.view_index = 2, .expected = TextureNumericType::Float});

    std::vector<PixelFormat> bound{PixelFormat::R32_UINT, PixelFormat::A8B8G8R8_UNORM,
                                   PixelFormat::R32_FLOAT};
    std::vector<bool> is_null{false, false, false};
    const auto type_at = [&](uint32_t idx, TextureNumericType expected) noexcept {
        return is_null[idx] ? expected : VideoCommon::PixelFormatNumericType(bound[idx]);
    };

    int build_count{};
    const auto build = [&] { return std::make_unique<FakePipeline>(++build_count); };

    Check(cache.Matches(type_at), "initial R32_UINT + R32_FLOAT matches primary");

    // A null view on an integer binding must not trigger a false-positive variant build.
    bound[0] = PixelFormat::A8B8G8R8_UNORM;
    is_null[0] = true;
    Check(cache.Matches(type_at), "null view on UnsignedInt binding does not mismatch");
    is_null[0] = false;

    // Switch binding 0 from R32_UINT to R32_SINT: must build a variant once and reuse it.
    bound[0] = PixelFormat::R32_SINT;
    Check(!cache.Matches(type_at), "R32_SINT does not match UnsignedInt primary");
    FakePipeline* const sint_variant = cache.FindOrBuild(type_at, build);
    Check(sint_variant != nullptr && sint_variant->id == 1 && build_count == 1,
          "first mismatch builds variant 1");
    FakePipeline* const sint_again = cache.FindOrBuild(type_at, build);
    Check(sint_again == sint_variant && build_count == 1,
          "repeated R32_SINT reuses cached variant 1");

    // Switch binding 2 from R32_FLOAT to R32_UINT as well: builds a second variant.
    bound[2] = PixelFormat::R32_UINT;
    FakePipeline* const both_variant = cache.FindOrBuild(type_at, build);
    Check(both_variant != nullptr && both_variant->id == 2 && build_count == 2,
          "second distinct combination builds variant 2");

    // Switching back to the first variant reuses it without rebuilding.
    bound[2] = PixelFormat::R32_FLOAT;
    Check(cache.FindOrBuild(type_at, build) == sint_variant && build_count == 2,
          "switching back to R32_SINT + R32_FLOAT reuses variant 1");

    // Switching back to primary's types matches primary again.
    bound[0] = PixelFormat::R32_UINT;
    Check(cache.Matches(type_at) && build_count == 2,
          "switching back to R32_UINT + R32_FLOAT matches primary");

    // A failed build (nullptr) is recorded for that key and does not trigger rebuild loops.
    bound[0] = PixelFormat::R32_FLOAT;
    int failed_builds{};
    const auto build_fail = [&]() -> std::unique_ptr<FakePipeline> {
        ++failed_builds;
        return nullptr;
    };
    Check(cache.FindOrBuild(type_at, build_fail) == nullptr && failed_builds == 1,
          "failed variant build returns null");
    Check(cache.FindOrBuild(type_at, build_fail) == nullptr && failed_builds == 1,
          "failed variant key is cached and not rebuilt in a loop");
}

} // namespace

int main() {
    TestPixelFormatNumericType();
    TestCollectNumericTypeBindings();
    TestVariantCacheSwitching();
    if (failures != 0) {
        std::fprintf(stderr, "%u failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
