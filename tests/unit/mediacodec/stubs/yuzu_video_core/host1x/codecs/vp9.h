#pragma once
#include "state.h"
#include <cstdint>
namespace Tegra::Decoder {
class VP9 {
public:
    explicit VP9(Host1x::Host1x&) {
        ++MediaCodecTest::vp9_instances;
        MediaCodecTest::vp9_compositions = 0;
    }
    void ComposeFrame(const auto&) { ++MediaCodecTest::vp9_compositions; }
    bool IsKeyFrame() const { return true; }
    bool WasFrameHidden() const { return true; }
    std::pair<uint32_t,uint32_t> GetFrameDimensions() const { return {64,32}; }
    std::span<const uint8_t> GetFrameBytes() const { return MediaCodecTest::VP9; }
};
}
