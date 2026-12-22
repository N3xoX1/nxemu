// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/voice/voice_state.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {

struct BiquadFilterParameter {
    /* 0x00 */ bool enabled;
    /* 0x02 */ std::array<s16, 3> b;
    /* 0x08 */ std::array<s16, 2> a;
};
static_assert(sizeof(BiquadFilterParameter) == 0xC,
              "BiquadFilterParameter has the wrong size!");

struct BiquadFilterParameter2 {
    /* 0x00 */ bool enabled;
    /* 0x01 */ u8 reserved1;
    /* 0x02 */ u8 reserved2;
    /* 0x03 */ u8 reserved3;
    /* 0x04 */ std::array<f32, 3> numerator;   // b0, b1, b2
    /* 0x10 */ std::array<f32, 2> denominator; // a1, a2 (a0 = 1)
};
static_assert(sizeof(BiquadFilterParameter2) == 0x18,
              "BiquadFilterParameter2 has the wrong size!");

struct BiquadFilterCommand : CommandHeader {
    void Dump(const AudioRenderer::CommandListProcessor& processor, std::string& string);
    void Process(const AudioRenderer::CommandListProcessor& processor);
    bool Verify(const AudioRenderer::CommandListProcessor& processor);

    s16 input;
    s16 output;
    BiquadFilterParameter biquad;
    BiquadFilterParameter2 biquad_float; // REV15+
    WorkbufferOffset state{NoWorkbufferOffset};
    bool needs_init;
    bool use_float_processing;
    bool use_float_coefficients; // REV15+
};

void ApplyBiquadFilterFloat(std::span<s32> output, std::span<const s32> input,
                            std::array<s16, 3>& b, std::array<s16, 2>& a,
                            VoiceState::BiquadFilterState& state, const u32 sample_count);

void ApplyBiquadFilterFloat2(std::span<s32> output, std::span<const s32> input,
                             std::array<f32, 3>& b, std::array<f32, 2>& a,
                             VoiceState::BiquadFilterState& state, const u32 sample_count);

} // namespace AudioCore::Renderer
