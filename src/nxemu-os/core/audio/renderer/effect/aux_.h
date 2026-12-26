// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/command/effect/aux_.h"
#include "core/audio/renderer/effect/effect_info_base.h"
#include <cstdint>

namespace AudioCore::Renderer {
/**
 * Auxiliary Buffer used for Aux commands.
 * Send and return buffers are available (names from the game's perspective).
 * Send is read by the host, containing a buffer of samples to be used for whatever purpose.
 * Return is written by the host, writing a mix buffer back to the game.
 * This allows the game to use pre-processed samples skipping the other render processing,
 * and to examine or modify what the audio renderer has generated.
 */
class AuxInfo : public EffectInfoBase {
public:
    struct ParameterVersion1 {
        /* 0x00 */ std::array<int8_t, MaxMixBuffers> inputs;
        /* 0x18 */ std::array<int8_t, MaxMixBuffers> outputs;
        /* 0x30 */ uint32_t mix_buffer_count;
        /* 0x34 */ uint32_t sample_rate;
        /* 0x38 */ uint32_t count_max;
        /* 0x3C */ uint32_t mix_buffer_count_max;
        /* 0x40 */ uint64_t send_buffer_info_address;
        /* 0x48 */ uint64_t send_buffer_address;
        /* 0x50 */ uint64_t return_buffer_info_address;
        /* 0x58 */ uint64_t return_buffer_address;
        /* 0x60 */ uint32_t mix_buffer_sample_size;
        /* 0x64 */ uint32_t sample_count;
        /* 0x68 */ uint32_t mix_buffer_sample_count;
    };
    static_assert(sizeof(ParameterVersion1) <= sizeof(EffectInfoBase::InParameterVersion1),
                  "AuxInfo::ParameterVersion1 has the wrong size!");

    struct ParameterVersion2 {
        /* 0x00 */ std::array<int8_t, MaxMixBuffers> inputs;
        /* 0x18 */ std::array<int8_t, MaxMixBuffers> outputs;
        /* 0x30 */ uint32_t mix_buffer_count;
        /* 0x34 */ uint32_t sample_rate;
        /* 0x38 */ uint32_t count_max;
        /* 0x3C */ uint32_t mix_buffer_count_max;
        /* 0x40 */ uint64_t send_buffer_info_address;
        /* 0x48 */ uint64_t send_buffer_address;
        /* 0x50 */ uint64_t return_buffer_info_address;
        /* 0x58 */ uint64_t return_buffer_address;
        /* 0x60 */ uint32_t mix_buffer_sample_size;
        /* 0x64 */ uint32_t sample_count;
        /* 0x68 */ uint32_t mix_buffer_sample_count;
    };
    static_assert(sizeof(ParameterVersion2) <= sizeof(EffectInfoBase::InParameterVersion2),
                  "AuxInfo::ParameterVersion2 has the wrong size!");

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

    /**
     * Get a workbuffer assigned to this effect with the given index.
     *
     * @param index - Workbuffer index.
     * @return Address of the buffer.
     */
    uint64_t GetWorkbuffer(int32_t index) override;
};

} // namespace AudioCore::Renderer
