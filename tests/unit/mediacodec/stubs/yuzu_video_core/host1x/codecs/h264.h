#pragma once
#include "state.h"
#include <cstdint>
namespace Tegra::Decoder {
class H264 {
public:
    explicit H264(Host1x::Host1x&) {}
    auto ComposeFrame(const auto&, size_t* config, bool) {
        *config = MediaCodecTest::H264ConfigurationSize;
        return std::span<const uint8_t>{MediaCodecTest::H264};
    }
    std::pair<uint32_t,uint32_t> GetFrameDimensions() const { return {64,32}; }
};
}
