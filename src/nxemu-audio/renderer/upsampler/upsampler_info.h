// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/upsampler/upsampler_state.h"
#include "yuzu_common/common_types.h"

namespace AudioCore::Renderer
{
class UpsamplerManager;

struct UpsamplerInfo
{
    std::array<UpsamplerState, MaxChannels> states{};
    UpsamplerManager * manager{};
    CpuAddr samples_pos{};
    u32 sample_count{};
    u32 input_count{};
    bool enabled{};
    std::array<s16, MaxChannels> inputs{};
};

} // namespace AudioCore::Renderer
