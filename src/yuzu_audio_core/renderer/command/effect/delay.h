// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <vector>

#include "yuzu_audio_core/renderer/command/icommand.h"
#include "yuzu_audio_core/renderer/command/effect/effect_parameter_state.h"
#include "yuzu_audio_core/renderer/fixed_point.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {

struct DelayParameterVersion1 {
    /* 0x00 */ std::array<s8, MaxChannels> inputs;
    /* 0x06 */ std::array<s8, MaxChannels> outputs;
    /* 0x0C */ u16 channel_count_max;
    /* 0x0E */ u16 channel_count;
    /* 0x10 */ u32 delay_time_max;
    /* 0x14 */ u32 delay_time;
    /* 0x18 */ Common::FixedPoint<18, 14> sample_rate;
    /* 0x1C */ Common::FixedPoint<18, 14> in_gain;
    /* 0x20 */ Common::FixedPoint<18, 14> feedback_gain;
    /* 0x24 */ Common::FixedPoint<18, 14> wet_gain;
    /* 0x28 */ Common::FixedPoint<18, 14> dry_gain;
    /* 0x2C */ Common::FixedPoint<18, 14> channel_spread;
    /* 0x30 */ Common::FixedPoint<18, 14> lowpass_amount;
    /* 0x34 */ EffectParameterState state;
};

struct DelayLine {
    Common::FixedPoint<50, 14> Read() const {
        return buffer[buffer_pos];
    }

    void Write(const Common::FixedPoint<50, 14> value) {
        buffer[buffer_pos] = value;
        buffer_pos = static_cast<u32>((buffer_pos + 1) % buffer.size());
    }

    s32 sample_count_max{};
    s32 sample_count{};
    std::vector<Common::FixedPoint<50, 14>> buffer{};
    u32 buffer_pos{};
    Common::FixedPoint<18, 14> decay_rate{};
};

struct DelayState {
    /* 0x000 */ std::array<s32, 8> unk_000;
    /* 0x020 */ std::array<DelayLine, MaxChannels> delay_lines;
    /* 0x0B0 */ Common::FixedPoint<18, 14> feedback_gain;
    /* 0x0B4 */ Common::FixedPoint<18, 14> delay_feedback_gain;
    /* 0x0B8 */ Common::FixedPoint<18, 14> delay_feedback_cross_gain;
    /* 0x0BC */ Common::FixedPoint<18, 14> lowpass_gain;
    /* 0x0C0 */ Common::FixedPoint<18, 14> lowpass_feedback_gain;
    /* 0x0C4 */ std::array<Common::FixedPoint<50, 14>, MaxChannels> lowpass_z;
};

/**
 * AudioRenderer command for a delay effect. Delays inputs mix buffers according to the parameters
 * and state, outputs receives the delayed samples.
 */
struct DelayCommand : CommandHeader {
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
    DelayParameterVersion1 parameter;
    /// State, updated each call
    WorkbufferOffset state{NoWorkbufferOffset};
    /// Game-supplied workbuffer (Unused)
    CpuAddr workbuffer;
    /// Is this effect enabled?
    bool effect_enabled;
};

} // namespace AudioCore::Renderer
