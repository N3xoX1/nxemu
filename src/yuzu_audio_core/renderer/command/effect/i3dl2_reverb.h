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

struct I3dl2ReverbParameterVersion1 {
    /* 0x00 */ std::array<s8, MaxChannels> inputs;
    /* 0x06 */ std::array<s8, MaxChannels> outputs;
    /* 0x0C */ u16 channel_count_max;
    /* 0x0E */ u16 channel_count;
    /* 0x10 */ char unk10[0x4];
    /* 0x14 */ u32 sample_rate;
    /* 0x18 */ f32 room_HF_gain;
    /* 0x1C */ f32 reference_HF;
    /* 0x20 */ f32 late_reverb_decay_time;
    /* 0x24 */ f32 late_reverb_HF_decay_ratio;
    /* 0x28 */ f32 room_gain;
    /* 0x2C */ f32 reflection_gain;
    /* 0x30 */ f32 reverb_gain;
    /* 0x34 */ f32 late_reverb_diffusion;
    /* 0x38 */ f32 reflection_delay;
    /* 0x3C */ f32 late_reverb_delay_time;
    /* 0x40 */ f32 late_reverb_density;
    /* 0x44 */ f32 dry_gain;
    /* 0x48 */ EffectParameterState state;
    /* 0x49 */ char unk49[0x3];
};

struct I3dl2DelayLine {
    void Initialize(const s32 delay_time) {
        max_delay = delay_time;
        buffer.resize(delay_time + 1, 0);
        buffer_end = &buffer[delay_time];
        output = &buffer[0];
        SetDelay(delay_time);
        wet_gain = 0.0f;
    }

    void SetDelay(const s32 delay_time) {
        if (max_delay < delay_time) {
            return;
        }
        delay = delay_time;
        input = &buffer[(output - buffer.data() + delay) % (max_delay + 1)];
    }

    Common::FixedPoint<50, 14> Tick(const Common::FixedPoint<50, 14> sample) {
        Write(sample);

        const Common::FixedPoint<50, 14> out_sample{Read()};

        output++;
        if (output >= buffer_end) {
            output = buffer.data();
        }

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
        const Common::FixedPoint<50, 14>* out{input - (index + 1)};
        if (out < buffer.data()) {
            out += max_delay + 1;
        }
        return *out;
    }

    std::vector<Common::FixedPoint<50, 14>> buffer{};
    Common::FixedPoint<50, 14>* buffer_end{};
    s32 max_delay{};
    Common::FixedPoint<50, 14>* input{};
    Common::FixedPoint<50, 14>* output{};
    s32 delay{};
    f32 wet_gain{};
};

struct I3dl2ReverbState {
    static constexpr u32 MaxDelayLines = 4;
    static constexpr u32 MaxDelayTaps = 20;

    f32 lowpass_0;
    f32 lowpass_1;
    f32 lowpass_2;
    I3dl2DelayLine early_delay_line;
    std::array<s32, MaxDelayTaps> early_tap_steps;
    f32 early_gain;
    f32 late_gain;
    s32 early_to_late_taps;
    std::array<I3dl2DelayLine, MaxDelayLines> fdn_delay_lines;
    std::array<I3dl2DelayLine, MaxDelayLines> decay_delay_lines0;
    std::array<I3dl2DelayLine, MaxDelayLines> decay_delay_lines1;
    f32 last_reverb_echo;
    I3dl2DelayLine center_delay_line;
    std::array<std::array<f32, 3>, MaxDelayLines> lowpass_coeff;
    std::array<f32, MaxDelayLines> shelf_filter;
    f32 dry_gain;
};

/**
 * AudioRenderer command for a I3DL2Reverb effect. Apply a reverb to inputs mix buffer according to
 * the I3DL2 spec, outputs receives the results.
 */
struct I3dl2ReverbCommand : CommandHeader {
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
    I3dl2ReverbParameterVersion1 parameter;
    /// State, updated each call
    WorkbufferOffset state{NoWorkbufferOffset};
    /// Game-supplied workbuffer (Unused)
    CpuAddr workbuffer;
    /// Is this effect enabled?
    bool effect_enabled;
};

} // namespace AudioCore::Renderer
