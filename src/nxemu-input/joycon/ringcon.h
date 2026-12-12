// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <vector>

#include "joycon/common_protocol.h"
#include "joycon/joycon_types.h"

class Joycon_RingConProtocol final : private JoyconCommonProtocol
{
public:
    explicit Joycon_RingConProtocol(std::shared_ptr<JoyconHandle> handle);

    InputDriverResult EnableRingCon();

    InputDriverResult DisableRingCon();

    InputDriverResult StartRingconPolling();

    bool IsEnabled() const;

private:
    InputDriverResult IsRingConnected(bool & is_connected);

    InputDriverResult ConfigureRing();

    bool m_isEnabled{};
};
