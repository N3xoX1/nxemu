// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "yuzu_common/param_package.h"
#include "yuzu_common/threadsafe_queue.h"
#include <nxemu-module-spec/input.h>

class InputEngine;
struct MappingData;

class MappingFactory
{
public:
    MappingFactory();

    void BeginMapping(PollingInputType type);

    [[nodiscard]] Common::ParamPackage GetNextInput();

    void RegisterInput(const MappingData & data);

    void StopMapping();

private:
    void RegisterButton(const MappingData & data);

    void RegisterStick(const MappingData & data);

    void RegisterMotion(const MappingData & data);

    bool IsDriverValid(const MappingData & data) const;

    Common::SPSCQueue<Common::ParamPackage> m_inputQueue;
    PollingInputType m_inputType{PollingInputType::None};
    bool m_isEnabled{};
    int m_firstAxis = -1;
    int m_secondAxis = -1;
};
