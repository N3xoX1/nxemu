// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "nxemu-audio/common/common.h"
#include "core/audio/renderer/effect/effect_info_base.h"
#include <cstdint>

namespace AudioCore::Renderer {

class BiquadFilterInfo : public EffectInfoBase {
public:
    struct ParameterVersion1 {
        /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
        /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
        /* 0x0C */ std::array<int16_t, 3> b;
        /* 0x12 */ std::array<int16_t, 2> a;
        /* 0x16 */ int8_t channel_count;
        /* 0x17 */ ParameterState state;
    };
    static_assert(sizeof(ParameterVersion1) <= sizeof(EffectInfoBase::InParameterVersion1),
                  "BiquadFilterInfo::ParameterVersion1 has the wrong size!");

    struct ParameterVersion2 {
        /* 0x00 */ std::array<int8_t, MaxChannels> inputs;
        /* 0x06 */ std::array<int8_t, MaxChannels> outputs;
        /* 0x0C */ uint32_t padding;
        /* 0x10 */ std::array<float, 3> b;
        /* 0x1C */ std::array<float, 2> a;
        /* 0x24 */ int8_t channel_count;
        /* 0x25 */ ParameterState state;
        /* 0x26 */ uint16_t reserved;
    };
    static_assert(sizeof(ParameterVersion2) <= sizeof(EffectInfoBase::InParameterVersion2),
                  "BiquadFilterInfo::ParameterVersion2 has the wrong size!");

    void SetFloatParameterFormat(bool enabled) {
        // Keep the REV15 format flag in unused parameter storage; effect slots cannot grow.
        parameter.back() = static_cast<uint8_t>(enabled);
    }

    [[nodiscard]] bool UsesFloatParameterFormat() const {
        return parameter.back() != 0;
    }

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

    void Restart() override;
};

} // namespace AudioCore::Renderer
