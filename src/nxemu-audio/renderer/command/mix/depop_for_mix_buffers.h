// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "nxemu-audio/renderer/command/icommand.h"
#include "nxemu-audio/renderer/fixed_point.h"
#include "yuzu_common/common_types.h"

class CommandListProcessor;

// Adds each mix buffer's decaying depop sample to its new samples, to avoid pops.
struct DepopForMixBuffersCommand : CommandHeader
{
    void Dump(const CommandListProcessor & processor, std::string & string);
    void Process(const CommandListProcessor & processor);
    bool Verify(const CommandListProcessor & processor);

    u32 input;
    u32 count;
    Common::FixedPoint<49, 15> decay;
    WorkbufferOffset depop_buffer{NoWorkbufferOffset}; // Last sample of every mix buffer
};
