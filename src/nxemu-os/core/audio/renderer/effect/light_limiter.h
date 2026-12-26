// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/command/effect/light_limiter.h"
#include "core/audio/renderer/effect/effect_info_base.h"
#include <cstdint>
#include <memory>

namespace AudioCore::Renderer {

class LightLimiterInfo : public EffectInfoBase {
public:
    using ProcessingMode = LightLimiterProcessingMode;

    struct ParameterVersion1 {
        /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
        /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
        /* 0x0C */ uint16_t channel_count_max;
        /* 0x0E */ uint16_t channel_count;
        /* 0x10 */ uint32_t sample_rate;
        /* 0x14 */ int32_t look_ahead_time_max;
        /* 0x18 */ int32_t attack_time;
        /* 0x1C */ int32_t release_time;
        /* 0x20 */ int32_t look_ahead_time;
        /* 0x24 */ float attack_coeff;
        /* 0x28 */ float release_coeff;
        /* 0x2C */ float threshold;
        /* 0x30 */ float input_gain;
        /* 0x34 */ float output_gain;
        /* 0x38 */ int32_t look_ahead_samples_min;
        /* 0x3C */ int32_t look_ahead_samples_max;
        /* 0x40 */ ParameterState state;
        /* 0x41 */ bool statistics_enabled;
        /* 0x42 */ bool statistics_reset_required;
        /* 0x43 */ ProcessingMode processing_mode;
    };
    static_assert(offsetof(ParameterVersion1, processing_mode) == 0x43);
    static_assert(sizeof(ParameterVersion1) <= sizeof(EffectInfoBase::InParameterVersion1),
                  "LightLimiterInfo::ParameterVersion1 has the wrong size!");

    using ParameterVersion2 = LightLimiterParameterVersion2;
    static_assert(sizeof(ParameterVersion2) <= sizeof(EffectInfoBase::InParameterVersion2),
                  "LightLimiterInfo::ParameterVersion2 has the wrong size!");

    using State = LightLimiterState;
    static_assert(sizeof(State) <= sizeof(EffectInfoBase::State),
                  "LightLimiterInfo::State has the wrong size!");

    using StatisticsInternal = LightLimiterStatistics;

    /**
     * Update the info with new parameters, version 1.
     *
     * @param error_info  - Used to write call result code.
     * @param in_params   - New parameters to update the info with.
     * @param pool_mapper - Pool for mapping buffers.
     */
    void Update(BehaviorInfo::ErrorInfo& error_info, const InParameterVersion1& in_params,
                const PoolMapper& pool_mapper) override;

    /**
     * Update the info with new parameters, version 2.
     *
     * @param error_info  - Used to write call result code.
     * @param in_params   - New parameters to update the info with.
     * @param pool_mapper - Pool for mapping buffers.
     */
    void Update(BehaviorInfo::ErrorInfo& error_info, const InParameterVersion2& in_params,
                const PoolMapper& pool_mapper) override;

    /**
     * Update the info after command generation. Usually only changes its state.
     */
    void UpdateForCommandGeneration() override;

    void ReleaseState() override {
        std::destroy_at(reinterpret_cast<State*>(state.data()));
        state.fill(0);
    }

    /**
     * Initialize a new limiter statistics result state. Version 2 only.
     *
     * @param result_state - Result state to initialize.
     */
    void InitializeResultState(EffectResultState& result_state) override;

    /**
     * Update the host-side limiter statistics with the ADSP-side one. Version 2 only.
     *
     * @param cpu_state - Host-side result state to update.
     * @param dsp_state - AudioRenderer-side result state to update from.
     */
    void UpdateResultState(EffectResultState& cpu_state, EffectResultState& dsp_state) override;

    /**
     * Get a workbuffer assigned to this effect with the given index.
     *
     * @param index - Workbuffer index.
     * @return Address of the buffer.
     */
    uint64_t GetWorkbuffer(int32_t index) override;
};

} // namespace AudioCore::Renderer
