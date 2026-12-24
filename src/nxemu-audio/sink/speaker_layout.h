// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

// Speaker positions of an output, one bit each.
struct Speaker
{
    static constexpr uint32_t FrontLeft = 1U << 0;
    static constexpr uint32_t FrontRight = 1U << 1;
    static constexpr uint32_t FrontCenter = 1U << 2;
    static constexpr uint32_t LowFrequency = 1U << 3;
    static constexpr uint32_t BackLeft = 1U << 4;
    static constexpr uint32_t BackRight = 1U << 5;
    static constexpr uint32_t SideLeft = 1U << 6;
    static constexpr uint32_t SideRight = 1U << 7;

    static constexpr bool HasAll(uint32_t speakers, uint32_t positions)
    {
        return (speakers & positions) == positions;
    }
};

// 5.1 only with six channels or more and speakers that include the front pair, the center and
// a surround pair (LFE optional): an interface's discrete outputs are not surround.
constexpr uint32_t SurroundPolicy(uint32_t channels, std::optional<uint32_t> speakers)
{
    if (channels < 6 || !speakers)
    {
        return 2;
    }
    const bool surround_pair = Speaker::HasAll(*speakers, Speaker::BackLeft | Speaker::BackRight) || Speaker::HasAll(*speakers, Speaker::SideLeft | Speaker::SideRight);
    return Speaker::HasAll(*speakers, Speaker::FrontLeft | Speaker::FrontRight | Speaker::FrontCenter) && surround_pair ? 6 : 2;
}

// Reads the speakers on each call (macOS: preferred layout, Windows: channel mask, Linux:
// PulseAudio channel map). Use from one thread at a time, never from an audio callback.
class SpeakerLayout
{
public:
    SpeakerLayout();
    ~SpeakerLayout();

    SpeakerLayout(const SpeakerLayout &) = delete;
    SpeakerLayout & operator=(const SpeakerLayout &) = delete;

    // Logs when the policy limits the channels.
    uint32_t HostChannels(uint32_t channels, std::string_view device_name);

    // An empty or unknown name reads the default output. std::nullopt when the system doesn't say.
    std::optional<uint32_t> QuerySpeakers(std::string_view device_name);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    // The last result of HostChannels, so that only changes are logged
    std::optional<uint32_t> logged_speakers;
    uint32_t logged_channels{};
};

static_assert(SurroundPolicy(6, Speaker::FrontLeft | Speaker::FrontRight | Speaker::FrontCenter | Speaker::LowFrequency | Speaker::SideLeft | Speaker::SideRight) == 6);
static_assert(SurroundPolicy(6, Speaker::FrontLeft | Speaker::FrontRight | Speaker::FrontCenter | Speaker::BackLeft | Speaker::BackRight) == 6);
static_assert(SurroundPolicy(22, Speaker::FrontLeft | Speaker::FrontRight) == 2);
static_assert(SurroundPolicy(8, std::nullopt) == 2);
static_assert(SurroundPolicy(6, Speaker::FrontLeft | Speaker::FrontRight | Speaker::BackLeft | Speaker::BackRight) == 2);
static_assert(SurroundPolicy(2, 0xFF) == 2);
