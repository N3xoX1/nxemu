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

struct ReverbParameterVersion2 {
    /* 0x00 */ std::array<s8, MaxChannels> inputs;
    /* 0x06 */ std::array<s8, MaxChannels> outputs;
    /* 0x0C */ u16 channel_count_max;
    /* 0x0E */ u16 channel_count;
    /* 0x10 */ u32 sample_rate;
    /* 0x14 */ u32 early_mode;
    /* 0x18 */ s32 early_gain;
    /* 0x1C */ s32 pre_delay;
    /* 0x20 */ s32 late_mode;
    /* 0x24 */ s32 late_gain;
    /* 0x28 */ s32 decay_time;
    /* 0x2C */ s32 high_freq_decay_ratio;
    /* 0x30 */ s32 colouration;
    /* 0x34 */ s32 base_gain;
    /* 0x38 */ s32 wet_gain;
    /* 0x3C */ s32 dry_gain;
    /* 0x40 */ EffectParameterState state;
};

struct ReverbDelayLine {
    void Initialize(const s32 delay_time, const f32 decay_rate) {
        buffer.resize(delay_time + 1, 0);
        buffer_end = &buffer[delay_time];
        output = &buffer[0];
        input = &buffer[0];
        decay = decay_rate;
        sample_count_max = delay_time;
        SetDelay(delay_time);
    }

    void SetDelay(const s32 delay_time) {
        if (sample_count_max < delay_time) {
            return;
        }
        sample_count = delay_time;
    }

    Common::FixedPoint<50, 14> Tick(const Common::FixedPoint<50, 14> sample) {
        const Common::FixedPoint<50, 14> out_sample{Read()};

        output++;
        if (output >= buffer_end) {
            output = buffer.data();
        }

        Write(sample);
        return out_sample;
    }

    Common::FixedPoint<50, 14> Read() const {
        return *output;
    }

    void Write(const Common::FixedPoint<50, 14> sample) {
        *input = sample;
        input++;
        if (input >= buffer_end) {
            input = buffer.data();
        }
    }

    Common::FixedPoint<50, 14> TapOut(const s32 index) const {
        const Common::FixedPoint<50, 14>* out{input - index};
        if (out < buffer.data()) {
            out += sample_count;
        }
        if (out >= buffer_end) {
            out = buffer.data() + ((out - buffer.data()) % (sample_count_max + 1));
        }
        return *out;
    }

    s32 sample_count{};
    s32 sample_count_max{};
    std::vector<Common::FixedPoint<50, 14>> buffer{};
    Common::FixedPoint<50, 14>* buffer_end;
    Common::FixedPoint<50, 14>* input{};
    Common::FixedPoint<50, 14>* output{};
    Common::FixedPoint<50, 14> decay{};
};

struct ReverbState {
    static constexpr u32 MaxDelayLines = 4;
    static constexpr u32 MaxDelayTaps = 10;
    static constexpr u32 NumEarlyModes = 5;
    static constexpr u32 NumLateModes = 5;

    ReverbDelayLine pre_delay_line;
    ReverbDelayLine center_delay_line;
    std::array<s32, MaxDelayTaps> early_delay_times;
    std::array<Common::FixedPoint<50, 14>, MaxDelayTaps> early_gains;
    s32 pre_delay_time;
    std::array<ReverbDelayLine, MaxDelayLines> decay_delay_lines;
    std::array<ReverbDelayLine, MaxDelayLines> fdn_delay_lines;
    std::array<Common::FixedPoint<50, 14>, MaxDelayLines> hf_decay_gain;
    std::array<Common::FixedPoint<50, 14>, MaxDelayLines> hf_decay_prev_gain;
    std::array<Common::FixedPoint<50, 14>, MaxDelayLines> prev_feedback_output;
};

/**
 * AudioRenderer command for a Reverb effect. Apply a reverb to inputs mix buffer, outputs receives
 * the results.
 */
struct ReverbCommand : CommandHeader {
    /**
     * Print this command's information to a string.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @param string - The string to print into.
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
    ReverbParameterVersion2 parameter;
    /// State, updated each call
    WorkbufferOffset state{NoWorkbufferOffset};
    /// Game-supplied workbuffer (Unused)
    CpuAddr workbuffer;
    /// Is this effect enabled?
    bool effect_enabled;
    /// Is a longer pre-delay time supported?
    bool long_size_pre_delay_supported;
};

} // namespace AudioCore::Renderer
