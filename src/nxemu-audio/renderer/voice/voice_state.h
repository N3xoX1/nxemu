// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/fixed_point.h"

// The DSP works on its own copy; the host-side state picks it up on the next update.
struct VoiceState
{
    struct BiquadFilterState
    {
        int64_t s0;
        int64_t s1;
        int64_t s2;
        int64_t s3;
    };

    struct AdpcmContext
    {
        uint16_t header;
        int16_t yn0;
        int16_t yn1;
    };

    uint64_t played_sample_count;
    uint32_t offset;
    uint32_t wave_buffer_index;

    std::array<bool, MaxWaveBuffers> wave_buffer_valid;
    uint32_t wave_buffers_consumed; // Reported back to the game

    std::array<int16_t, MaxWaveBuffers * 2> sample_history;
    Common::FixedPoint<49, 15> fraction;
    AdpcmContext adpcm_context;

    std::array<std::array<BiquadFilterState, MaxBiquadFilters>, MaxBiquadFilters> biquad_states;
    std::array<int32_t, MaxMixBuffers> previous_samples;
    uint32_t external_context_size; // Unused
    bool external_context_enabled;  // Unused
    bool voice_dropped;
    int32_t loop_count;
};
