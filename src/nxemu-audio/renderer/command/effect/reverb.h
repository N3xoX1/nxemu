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

struct ReverbParameterVersion2
{
    /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
    /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
    /* 0x0C */ uint16_t channel_count_max;
    /* 0x0E */ uint16_t channel_count;
    /* 0x10 */ uint32_t sample_rate;
    /* 0x14 */ uint32_t early_mode;
    /* 0x18 */ int32_t early_gain;
    /* 0x1C */ int32_t pre_delay;
    /* 0x20 */ int32_t late_mode;
    /* 0x24 */ int32_t late_gain;
    /* 0x28 */ int32_t decay_time;
    /* 0x2C */ int32_t high_freq_decay_ratio;
    /* 0x30 */ int32_t colouration;
    /* 0x34 */ int32_t base_gain;
    /* 0x38 */ int32_t wet_gain;
    /* 0x3C */ int32_t dry_gain;
    /* 0x40 */ EffectParameterState state;
};

struct ReverbDelayLine
{
    void Initialize(const int32_t delay_time, const float decay_rate)
    {
        buffer.resize(delay_time + 1, 0);
        buffer_end = &buffer[delay_time];
        output = &buffer[0];
        input = &buffer[0];
        decay = decay_rate;
        sample_count_max = delay_time;
        SetDelay(delay_time);
    }

    void SetDelay(const int32_t delay_time)
    {
        if (sample_count_max < delay_time)
        {
            return;
        }
        sample_count = delay_time;
    }

    Common::FixedPoint<50, 14> Tick(const Common::FixedPoint<50, 14> sample)
    {
        const Common::FixedPoint<50, 14> out_sample{Read()};

        output++;
        if (output >= buffer_end)
        {
            output = buffer.data();
        }

        Write(sample);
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
        const Common::FixedPoint<50, 14> * out{input - index};
        if (out < buffer.data())
        {
            out += sample_count;
        }
        if (out >= buffer_end)
        {
            out = buffer.data() + ((out - buffer.data()) % (sample_count_max + 1));
        }
        return *out;
    }

    int32_t sample_count{};
    int32_t sample_count_max{};
    std::vector<Common::FixedPoint<50, 14>> buffer{};
    Common::FixedPoint<50, 14> * buffer_end;
    Common::FixedPoint<50, 14> * input{};
    Common::FixedPoint<50, 14> * output{};
    Common::FixedPoint<50, 14> decay{};
};

struct ReverbState
{
    static constexpr uint32_t MaxDelayLines = 4;
    static constexpr uint32_t MaxDelayTaps = 10;
    static constexpr uint32_t NumEarlyModes = 5;
    static constexpr uint32_t NumLateModes = 5;

    ReverbDelayLine pre_delay_line;
    ReverbDelayLine center_delay_line;
    std::array<int32_t, MaxDelayTaps> early_delay_times;
    std::array<Common::FixedPoint<50, 14>, MaxDelayTaps> early_gains;
    int32_t pre_delay_time;
    std::array<ReverbDelayLine, MaxDelayLines> decay_delay_lines;
    std::array<ReverbDelayLine, MaxDelayLines> fdn_delay_lines;
    std::array<Common::FixedPoint<50, 14>, MaxDelayLines> hf_decay_gain;
    std::array<Common::FixedPoint<50, 14>, MaxDelayLines> hf_decay_prev_gain;
    std::array<Common::FixedPoint<50, 14>, MaxDelayLines> prev_feedback_output;
};

struct ReverbCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxChannels> inputs;
    std::array<int16_t, MaxChannels> outputs;
    ReverbParameterVersion2 parameter;
    WorkbufferOffset state{NoWorkbufferOffset};
    CpuAddr workbuffer; // Unused
    bool effect_enabled;
    bool long_size_pre_delay_supported;
};
