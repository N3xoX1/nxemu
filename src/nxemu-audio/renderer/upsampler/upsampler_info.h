// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/upsampler/upsampler_state.h"

namespace AudioCore::Renderer
{
class UpsamplerManager;
}

struct UpsamplerInfo
{
    std::array<UpsamplerState, MaxChannels> states{};
    AudioCore::Renderer::UpsamplerManager * manager{};
    CpuAddr samples_pos{};
    uint32_t sample_count{};
    uint32_t input_count{};
    bool enabled{};
    std::array<int16_t, MaxChannels> inputs{};
};
