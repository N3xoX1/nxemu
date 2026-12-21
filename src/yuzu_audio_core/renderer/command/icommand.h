// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_audio_core/common/common.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {
using namespace ::AudioCore::ADSP;

enum class CommandId : u8 {
    /* 0x00 */ Invalid,
    /* 0x01 */ DataSourcePcmInt16Version1,
    /* 0x02 */ DataSourcePcmInt16Version2,
    /* 0x03 */ DataSourcePcmFloatVersion1,
    /* 0x04 */ DataSourcePcmFloatVersion2,
    /* 0x05 */ DataSourceAdpcmVersion1,
    /* 0x06 */ DataSourceAdpcmVersion2,
    /* 0x07 */ Volume,
    /* 0x08 */ VolumeRamp,
    /* 0x09 */ BiquadFilter,
    /* 0x0A */ Mix,
    /* 0x0B */ MixRamp,
    /* 0x0C */ MixRampGrouped,
    /* 0x0D */ DepopPrepare,
    /* 0x0E */ DepopForMixBuffers,
    /* 0x0F */ Delay,
    /* 0x10 */ Upsample,
    /* 0x11 */ DownMix6chTo2ch,
    /* 0x12 */ Aux,
    /* 0x13 */ DeviceSink,
    /* 0x14 */ CircularBufferSink,
    /* 0x15 */ Reverb,
    /* 0x16 */ I3dl2Reverb,
    /* 0x17 */ Performance,
    /* 0x18 */ ClearMixBuffer,
    /* 0x19 */ CopyMixBuffer,
    /* 0x1A */ LightLimiterVersion1,
    /* 0x1B */ LightLimiterVersion2,
    /* 0x1C */ MultiTapBiquadFilter,
    /* 0x1D */ Capture,
    /* 0x1E */ Compressor,
};

constexpr u32 CommandMagic{0xCAFEBABE};

// Commands are plain data packed back to back for the ADSP, so each keeps the next 8-byte aligned
struct alignas(8) CommandHeader {
    /// Command magic 0xCAFEBABE
    u32 magic{};
    /// Command enabled
    bool enabled{};
    /// Type of this command (see CommandId)
    CommandId type{};
    /// Size of this command
    s16 size{};
    /// Estimated processing time for this command
    u32 estimated_process_time{};
    /// Node id of the voice or mix this command was generated from
    u32 node_id{};
};

} // namespace AudioCore::Renderer
