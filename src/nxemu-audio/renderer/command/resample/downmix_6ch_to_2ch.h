// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer
{
class CommandListProcessor;
}

namespace AudioCore::Renderer
{

// Inputs are in SMPTE order: front left, front right, center, LFE, back left, back right.
struct DownMix6chTo2chCommand : CommandHeader
{
    void Dump(const AudioRenderer::CommandListProcessor & processor, std::string & string);
    void Process(const AudioRenderer::CommandListProcessor & processor);
    bool Verify(const AudioRenderer::CommandListProcessor & processor);

    std::array<s16, MaxChannels> inputs;
    std::array<s16, MaxChannels> outputs;
    std::array<Common::FixedPoint<48, 16>, 4> down_mix_coeff;
};

} // namespace AudioCore::Renderer
