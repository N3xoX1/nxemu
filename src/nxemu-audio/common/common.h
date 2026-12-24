// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <limits>
#include <numeric>
#include <span>

#include "common/asserts.h"

using CpuAddr = uint64_t;
using WorkbufferOffset = uint64_t;
constexpr WorkbufferOffset NoWorkbufferOffset{~WorkbufferOffset{0}};

enum class PlayState : uint8_t
{
    Started,
    Stopped,
    Paused,
};

enum class SrcQuality : uint8_t
{
    Medium,
    High,
    Low,
};

enum class SampleFormat : uint8_t
{
    Invalid,
    PcmInt8,
    PcmInt16,
    PcmInt24,
    PcmInt32,
    PcmFloat,
    Adpcm,
};

enum class SessionTypes
{
    AudioIn,
    AudioOut,
    FinalOutputRecorder,
};

enum class Channels : uint32_t
{
    FrontLeft,
    FrontRight,
    Center,
    LFE,
    BackLeft,
    BackRight,
};

// These are used by Delay, Reverb and I3dl2Reverb prior to Revision 11.
enum class OldChannels : uint32_t
{
    FrontLeft,
    FrontRight,
    BackLeft,
    BackRight,
    Center,
    LFE,
};

constexpr uint32_t BufferCount = 32;

constexpr uint32_t MaxRendererSessions = 2;
constexpr uint32_t TargetSampleCount = 240;
constexpr uint32_t TargetSampleRate = 48'000;
constexpr uint32_t MaxChannels = 6;
constexpr uint32_t MaxMixBuffers = 24;
constexpr uint32_t MaxWaveBuffers = 4;
constexpr int32_t LowestVoicePriority = 0xFF;
constexpr int32_t HighestVoicePriority = 0;
constexpr uint32_t BufferAlignment = 0x40;
constexpr uint32_t WorkbufferAlignment = 0x1000;
constexpr int32_t FinalMixId = 0;
constexpr int32_t InvalidDistanceFromFinalMix = std::numeric_limits<int32_t>::min();
constexpr int32_t UnusedSplitterId = -1;
constexpr int32_t UnusedMixId = std::numeric_limits<int32_t>::max();
constexpr uint32_t InvalidNodeId = 0xF0000000;
constexpr int32_t InvalidProcessOrder = -1;
constexpr uint32_t MaxBiquadFilters = 2;
constexpr uint32_t MaxEffects = 256;

constexpr bool IsChannelCountValid(uint16_t channel_count)
{
    return channel_count <= 6 && (channel_count == 1 || channel_count == 2 || channel_count == 4 || channel_count == 6);
}

constexpr void UseOldChannelMapping(std::span<int16_t> inputs, std::span<int16_t> outputs)
{
    constexpr uint32_t old_center{static_cast<uint32_t>(OldChannels::Center)};
    constexpr uint32_t new_center{static_cast<uint32_t>(Channels::Center)};
    constexpr uint32_t old_lfe{static_cast<uint32_t>(OldChannels::LFE)};
    constexpr uint32_t new_lfe{static_cast<uint32_t>(Channels::LFE)};

    int16_t center{inputs[old_center]};
    int16_t lfe{inputs[old_lfe]};
    inputs[old_center] = inputs[new_center];
    inputs[old_lfe] = inputs[new_lfe];
    inputs[new_center] = center;
    inputs[new_lfe] = lfe;

    center = outputs[old_center];
    lfe = outputs[old_lfe];
    outputs[old_center] = outputs[new_center];
    outputs[old_lfe] = outputs[new_lfe];
    outputs[new_center] = center;
    outputs[new_lfe] = lfe;
}

constexpr uint32_t GetSplitterInParamHeaderMagic()
{
    return 'S' | 'N' << 8 | 'D' << 16 | 'H' << 24;
}

constexpr uint32_t GetSplitterInfoMagic()
{
    return 'S' | 'N' << 8 | 'D' << 16 | 'I' << 24;
}

constexpr uint32_t GetSplitterSendDataMagic()
{
    return 'S' | 'N' << 8 | 'D' << 16 | 'D' << 24;
}

constexpr uint64_t GetSampleFormatByteSize(SampleFormat format)
{
    switch (format)
    {
    case SampleFormat::PcmInt8:
        return 1;
    case SampleFormat::PcmInt16:
        return 2;
    case SampleFormat::PcmInt24:
        return 3;
    case SampleFormat::PcmInt32:
    case SampleFormat::PcmFloat:
        return 4;
    default:
        return 2;
    }
}
