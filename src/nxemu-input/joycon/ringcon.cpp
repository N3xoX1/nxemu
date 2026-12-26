// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/ringcon.h"
#include "device_interface.h"
#include "yuzu_common/logging/log.h"

Joycon_RingConProtocol::Joycon_RingConProtocol(std::shared_ptr<JoyconHandle> handle) :
    JoyconCommonProtocol(std::move(handle))
{
}

InputDriverResult Joycon_RingConProtocol::EnableRingCon()
{
    LOG_DEBUG(Input, "Enable Ringcon");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};

    if (result == InputDriverResult::Success)
    {
        result = SetReportMode(Joycon_ReportMode::STANDARD_FULL_60HZ);
    }
    if (result == InputDriverResult::Success)
    {
        result = EnableMCU(true);
    }
    if (result == InputDriverResult::Success)
    {
        const Joycon_MCUConfig config{
            .command = Joycon_MCUCommand::ConfigureMCU,
            .sub_command = Joycon_MCUSubCommand::SetDeviceMode,
            .mode = Joycon_MCUMode::Standby,
            .crc = {},
        };
        result = ConfigureMCU(config);
    }

    return result;
}

InputDriverResult Joycon_RingConProtocol::DisableRingCon()
{
    LOG_DEBUG(Input, "Disable RingCon");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};

    if (result == InputDriverResult::Success)
    {
        result = EnableMCU(false);
    }

    m_isEnabled = false;

    return result;
}

InputDriverResult Joycon_RingConProtocol::StartRingconPolling()
{
    LOG_DEBUG(Input, "Enable Ringcon");
    Joycon_ScopedSetBlocking sb(this);
    InputDriverResult result{InputDriverResult::Success};
    bool is_connected = false;

    if (result == InputDriverResult::Success)
    {
        result = IsRingConnected(is_connected);
    }
    if (result == InputDriverResult::Success && is_connected)
    {
        LOG_INFO(Input, "Ringcon detected");
        result = ConfigureRing();
    }
    if (result == InputDriverResult::Success)
    {
        m_isEnabled = true;
    }

    return result;
}

InputDriverResult Joycon_RingConProtocol::IsRingConnected(bool & is_connected)
{
    LOG_DEBUG(Input, "IsRingConnected");
    constexpr std::size_t JOYCON_RING_CON_MAX_TRIES = 42;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;
    is_connected = false;

    do
    {
        const InputDriverResult result = SendSubCommand(Joycon_SubCommand::GET_EXTERNAL_DEVICE_INFO, {}, output);

        if (result != InputDriverResult::Success &&
            result != InputDriverResult::Timeout)
        {
            return result;
        }

        if (tries++ >= JOYCON_RING_CON_MAX_TRIES)
        {
            return InputDriverResult::NoDeviceDetected;
        }
    } while (output.external_device_id != Joycon_ExternalDeviceId::RingController);

    is_connected = true;
    return InputDriverResult::Success;
}

InputDriverResult Joycon_RingConProtocol::ConfigureRing()
{
    LOG_DEBUG(Input, "ConfigureRing");

    static constexpr std::array<uint8_t, 37> JOYCON_RING_CON_CONFIG{
        0x06, 0x03, 0x25, 0x06, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x16, 0xED, 0x34, 0x36,
        0x00, 0x00, 0x00, 0x0A, 0x64, 0x0B, 0xE6, 0xA9, 0x22, 0x00, 0x00, 0x04, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0xA8, 0xE1, 0x34, 0x36};

    const InputDriverResult result = SendSubCommand(Joycon_SubCommand::SET_EXTERNAL_FORMAT_CONFIG, JOYCON_RING_CON_CONFIG);

    if (result != InputDriverResult::Success)
    {
        return result;
    }

    static constexpr std::array<uint8_t, 4> JOYCON_RING_CON_POLLING_DATA{0x04, 0x01, 0x01, 0x02};
    return SendSubCommand(Joycon_SubCommand::ENABLE_EXTERNAL_POLLING, JOYCON_RING_CON_POLLING_DATA);
}

bool Joycon_RingConProtocol::IsEnabled() const
{
    return m_isEnabled;
}
