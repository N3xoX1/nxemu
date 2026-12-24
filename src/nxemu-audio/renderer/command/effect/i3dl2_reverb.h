// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "nxemu-audio/renderer/command/effect/effect_parameter_state.h"
#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/fixed_point.h"

class CommandListProcessor;

struct I3dl2ReverbParameterVersion1
{
    /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
    /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
    /* 0x0C */ uint16_t channel_count_max;
    /* 0x0E */ uint16_t channel_count;
    /* 0x10 */ char unk10[0x4];
    /* 0x14 */ uint32_t sample_rate;
    /* 0x18 */ float room_HF_gain;
    /* 0x1C */ float reference_HF;
    /* 0x20 */ float late_reverb_decay_time;
    /* 0x24 */ float late_reverb_HF_decay_ratio;
    /* 0x28 */ float room_gain;
    /* 0x2C */ float reflection_gain;
    /* 0x30 */ float reverb_gain;
    /* 0x34 */ float late_reverb_diffusion;
    /* 0x38 */ float reflection_delay;
    /* 0x3C */ float late_reverb_delay_time;
    /* 0x40 */ float late_reverb_density;
    /* 0x44 */ float dry_gain;
    /* 0x48 */ EffectParameterState state;
    /* 0x49 */ char unk49[0x3];
};

struct I3dl2DelayLine
{
    void Initialize(const int32_t delay_time)
    {
        max_delay = delay_time;
        buffer.resize(delay_time + 1, 0);
        buffer_end = &buffer[delay_time];
        output = &buffer[0];
        SetDelay(delay_time);
        wet_gain = 0.0f;
    }

    void SetDelay(const int32_t delay_time)
    {
        if (max_delay < delay_time)
        {
            return;
        }
        delay = delay_time;
        input = &buffer[(output - buffer.data() + delay) % (max_delay + 1)];
    }

    Common::FixedPoint<50, 14> Tick(const Common::FixedPoint<50, 14> sample)
    {
        Write(sample);

        const Common::FixedPoint<50, 14> out_sample{Read()};

        output++;
        if (output >= buffer_end)
        {
            output = buffer.data();
        }

        return out_sample;
    }

    Common::FixedPoint<50, 14> Read() const
    {
        return *output;
    }

    void Write(const Common::FixedPoint<50, 14> sample)
    {
        *input = sample;
        input++;
        if (input >= buffer_end)
        {
            input = buffer.data();
        }
    }

    Common::FixedPoint<50, 14> TapOut(const int32_t index) const
    {
        const Common::FixedPoint<50, 14> * out{input - (index + 1)};
        if (out < buffer.data())
        {
            out += max_delay + 1;
        }
        return *out;
    }

    std::vector<Common::FixedPoint<50, 14>> buffer{};
    Common::FixedPoint<50, 14> * buffer_end{};
    int32_t max_delay{};
    Common::FixedPoint<50, 14> * input{};
    Common::FixedPoint<50, 14> * output{};
    int32_t delay{};
    float wet_gain{};
};

struct I3dl2ReverbState
{
    static constexpr uint32_t MaxDelayLines = 4;
    static constexpr uint32_t MaxDelayTaps = 20;

    float lowpass_0;
    float lowpass_1;
    float lowpass_2;
    I3dl2DelayLine early_delay_line;
    std::array<int32_t, MaxDelayTaps> early_tap_steps;
    float early_gain;
    float late_gain;
    int32_t early_to_late_taps;
    std::array<I3dl2DelayLine, MaxDelayLines> fdn_delay_lines;
    std::array<I3dl2DelayLine, MaxDelayLines> decay_delay_lines0;
    std::array<I3dl2DelayLine, MaxDelayLines> decay_delay_lines1;
    float last_reverb_echo;
    I3dl2DelayLine center_delay_line;
    std::array<std::array<float, 3>, MaxDelayLines> lowpass_coeff;
    std::array<float, MaxDelayLines> shelf_filter;
    float dry_gain;
};

struct I3dl2ReverbCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxChannels> inputs;
    std::array<int16_t, MaxChannels> outputs;
    I3dl2ReverbParameterVersion1 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    CpuAddr workbuffer; // Unused
    bool effect_enabled;
};
