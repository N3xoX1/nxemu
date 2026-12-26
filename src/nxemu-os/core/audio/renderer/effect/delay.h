// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/command/effect/delay.h"
#include "core/audio/renderer/effect/effect_info_base.h"
#include <cstdint>
#include <memory>

namespace AudioCore::Renderer {

class DelayInfo : public EffectInfoBase {
public:
    using ParameterVersion1 = DelayParameterVersion1;
    static_assert(sizeof(ParameterVersion1) <= sizeof(EffectInfoBase::InParameterVersion1),
                  "DelayInfo::ParameterVersion1 has the wrong size!");

    struct ParameterVersion2 {
        /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
        /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
        /* 0x0C */ int16_t channel_count_max;
        /* 0x0E */ int16_t channel_count;
        /* 0x10 */ int32_t delay_time_max;
        /* 0x14 */ int32_t delay_time;
        /* 0x18 */ int32_t sample_rate;
        /* 0x1C */ int32_t in_gain;
        /* 0x20 */ int32_t feedback_gain;
        /* 0x24 */ int32_t wet_gain;
        /* 0x28 */ int32_t dry_gain;
        /* 0x2C */ int32_t channel_spread;
        /* 0x30 */ int32_t lowpass_amount;
        /* 0x34 */ ParameterState state;
    };
    static_assert(sizeof(ParameterVersion2) <= sizeof(EffectInfoBase::InParameterVersion2),
                  "DelayInfo::ParameterVersion2 has the wrong size!");

    using State = DelayState;
    static_assert(sizeof(State) <= sizeof(EffectInfoBase::State),
                  "DelayInfo::State has the wrong size!");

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
     * Initialize a new result state. Version 2 only, unused.
     *
     * @param result_state - Result state to initialize.
     */
    void InitializeResultState(EffectResultState& result_state) override;

    /**
     * Update the host-side state with the ADSP-side state. Version 2 only, unused.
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
