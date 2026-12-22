// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <optional>
#include <string_view>

#include "yuzu_common/common_types.h"

namespace AudioCore::Sink {

// Speaker positions of an output, one bit each.
namespace Speaker {
constexpr u32 FrontLeft = 1U << 0;
constexpr u32 FrontRight = 1U << 1;
constexpr u32 FrontCenter = 1U << 2;
constexpr u32 LowFrequency = 1U << 3;
constexpr u32 BackLeft = 1U << 4;
constexpr u32 BackRight = 1U << 5;
constexpr u32 SideLeft = 1U << 6;
constexpr u32 SideRight = 1U << 7;

constexpr bool HasAll(u32 speakers, u32 positions) {
    return (speakers & positions) == positions;
}
} // namespace Speaker

// 5.1 only with six channels or more and speakers that include the front pair, the center and
// a surround pair (LFE optional): an interface's discrete outputs are not surround.
constexpr u32 SurroundPolicy(u32 channels, std::optional<u32> speakers) {
    using namespace Speaker;
    if (channels < 6 || !speakers) {
        return 2;
    }
    const bool surround_pair =
        HasAll(*speakers, BackLeft | BackRight) || HasAll(*speakers, SideLeft | SideRight);
    return HasAll(*speakers, FrontLeft | FrontRight | FrontCenter) && surround_pair ? 6 : 2;
}

// Reads the speakers on each call (macOS: preferred layout, Windows: channel mask, Linux:
// PulseAudio channel map). Use from one thread at a time, never from an audio callback.
class SpeakerLayout {
public:
    SpeakerLayout();
    ~SpeakerLayout();

    SpeakerLayout(const SpeakerLayout&) = delete;
    SpeakerLayout& operator=(const SpeakerLayout&) = delete;

    // Logs when the policy limits the channels.
    u32 HostChannels(u32 channels, std::string_view device_name);

    // An empty or unknown name reads the default output. std::nullopt when the system doesn't say.
    std::optional<u32> QuerySpeakers(std::string_view device_name);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    // The last result of HostChannels, so that only changes are logged
    std::optional<u32> logged_speakers;
    u32 logged_channels{};
};

static_assert(SurroundPolicy(6, Speaker::FrontLeft | Speaker::FrontRight | Speaker::FrontCenter |
                                    Speaker::LowFrequency | Speaker::SideLeft |
                                    Speaker::SideRight) == 6);
static_assert(SurroundPolicy(6, Speaker::FrontLeft | Speaker::FrontRight | Speaker::FrontCenter |
                                    Speaker::BackLeft | Speaker::BackRight) == 6);
static_assert(SurroundPolicy(22, Speaker::FrontLeft | Speaker::FrontRight) == 2);
static_assert(SurroundPolicy(8, std::nullopt) == 2);
static_assert(SurroundPolicy(6, Speaker::FrontLeft | Speaker::FrontRight | Speaker::BackLeft |
                                    Speaker::BackRight) == 2);
static_assert(SurroundPolicy(2, 0xFF) == 2);

} // namespace AudioCore::Sink
