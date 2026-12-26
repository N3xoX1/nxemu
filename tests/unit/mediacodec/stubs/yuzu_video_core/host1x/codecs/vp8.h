#pragma once
#include "state.h"
#include <cstdint>
namespace Tegra::Decoder {
class VP8 {
public:
    explicit VP8(Host1x::Host1x&) {}
    template <typename State>
    std::span<const uint8_t> ComposeFrame(const State&) { return MediaCodecTest::H264; }
};
}
