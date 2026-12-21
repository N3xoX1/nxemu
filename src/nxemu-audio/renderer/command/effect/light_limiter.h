// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>

#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/command/effect/effect_parameter_state.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {

enum class LightLimiterProcessingMode : u8 {
    Mode0,
    Mode1,
};

struct LightLimiterParameterVersion2 {
    /* 0x00 */ std::array<s8, MaxChannels> inputs;
    /* 0x06 */ std::array<s8, MaxChannels> outputs;
    /* 0x0C */ u16 channel_count_max;
    /* 0x0E */ u16 channel_count;
    /* 0x10 */ u32 sample_rate;
    /* 0x14 */ s32 look_ahead_time_max;
    /* 0x18 */ s32 attack_time;
    /* 0x1C */ s32 release_time;
    /* 0x20 */ s32 look_ahead_time;
    /* 0x24 */ f32 attack_coeff;
    /* 0x28 */ f32 release_coeff;
    /* 0x2C */ f32 threshold;
    /* 0x30 */ f32 input_gain;
    /* 0x34 */ f32 output_gain;
    /* 0x38 */ s32 look_ahead_samples_min;
    /* 0x3C */ s32 look_ahead_samples_max;
    /* 0x40 */ EffectParameterState state;
    /* 0x41 */ bool statistics_enabled;
    /* 0x42 */ bool statistics_reset_required;
    /* 0x43 */ LightLimiterProcessingMode processing_mode;
};
static_assert(offsetof(LightLimiterParameterVersion2, processing_mode) == 0x43);

struct LightLimiterState {
    std::array<Common::FixedPoint<49, 15>, MaxChannels> samples_average;
    std::array<Common::FixedPoint<49, 15>, MaxChannels> compression_gain;
    std::array<s32, MaxChannels> look_ahead_sample_offsets;
    std::array<std::vector<Common::FixedPoint<49, 15>>, MaxChannels> look_ahead_sample_buffers;
};

struct LightLimiterStatistics {
    /* 0x00 */ std::array<f32, MaxChannels> channel_max_sample;
    /* 0x18 */ std::array<f32, MaxChannels> channel_compression_gain_min;
};
static_assert(sizeof(LightLimiterStatistics) == 0x30,
              "LightLimiterStatistics has the wrong size!");

/**
 * AudioRenderer command for limiting volume between a high and low threshold.
 * Version 1.
 */
struct LightLimiterVersion1Command : CommandHeader {
    /**
     * Print this command's information to a string.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @param string    - The string to print into.
     */
    void Dump(const AudioRenderer::CommandListProcessor& processor, std::string& string);

    /**
     * Process this command.
     *
     * @param processor - The CommandListProcessor processing this command.
     */
    void Process(const AudioRenderer::CommandListProcessor& processor);

    /**
     * Verify this command's data is valid.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @return True if the command is valid, otherwise false.
     */
    bool Verify(const AudioRenderer::CommandListProcessor& processor);

    /// Input mix buffer offsets for each channel
    std::array<s16, MaxChannels> inputs;
    /// Output mix buffer offsets for each channel
    std::array<s16, MaxChannels> outputs;
    /// Input parameters
    LightLimiterParameterVersion2 parameter;
    /// State, updated each call
    WorkbufferOffset state{NoWorkbufferOffset};
    /// Game-supplied workbuffer (Unused)
    CpuAddr workbuffer;
    /// Is this effect enabled?
    bool effect_enabled;
};

/**
 * AudioRenderer command for limiting volume between a high and low threshold.
 * Version 2 with output statistics.
 */
struct LightLimiterVersion2Command : CommandHeader {
    /**
     * Print this command's information to a string.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @param string    - The string to print into.
     */
    void Dump(const AudioRenderer::CommandListProcessor& processor, std::string& string);

    /**
     * Process this command.
     *
     * @param processor - The CommandListProcessor processing this command.
     */
    void Process(const AudioRenderer::CommandListProcessor& processor);

    /**
     * Verify this command's data is valid.
     *
     * @param processor - The CommandListProcessor processing this command.
     */
    bool Verify(const AudioRenderer::CommandListProcessor& processor);

    /// Input mix buffer offsets for each channel
    std::array<s16, MaxChannels> inputs;
    /// Output mix buffer offsets for each channel
    std::array<s16, MaxChannels> outputs;
    /// Input parameters
    LightLimiterParameterVersion2 parameter;
    /// State, updated each call
    WorkbufferOffset state{NoWorkbufferOffset};
    /// Game-supplied workbuffer (Unused)
    CpuAddr workbuffer;
    /// Optional statistics, sent back to the sysmodule
    WorkbufferOffset result_state{NoWorkbufferOffset};
    /// Is this effect enabled?
    bool effect_enabled;
};

} // namespace AudioCore::Renderer
