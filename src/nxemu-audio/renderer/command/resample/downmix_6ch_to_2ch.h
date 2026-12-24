// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/fixed_point.h"

class CommandListProcessor;

// Inputs are in SMPTE order: front left, front right, center, LFE, back left, back right.
struct DownMix6chTo2chCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    std::array<int16_t, MaxChannels> inputs;
    std::array<int16_t, MaxChannels> outputs;
    std::array<Common::FixedPoint<48, 16>, 4> down_mix_coeff;
};
