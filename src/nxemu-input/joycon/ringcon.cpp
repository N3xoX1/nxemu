// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/ringcon.h"
#include "input.h"
#include "yuzu_common/logging/log.h"

Joycon_RingConProtocol::Joycon_RingConProtocol(std::shared_ptr<JoyconHandle> handle) :
    JoyconCommonProtocol(std::move(handle))
{
}

Common::Input::DriverResult Joycon_RingConProtocol::EnableRingCon()
{
    LOG_DEBUG(Input, "Enable Ringcon");
    Joycon_ScopedSetBlocking sb(this);
    Common::Input::DriverResult result{Common::Input::DriverResult::Success};

    if (result == Common::Input::DriverResult::Success)
    {
        result = SetReportMode(Joycon_ReportMode::STANDARD_FULL_60HZ);
    }
    if (result == Common::Input::DriverResult::Success)
    {
        result = EnableMCU(true);
    }
    if (result == Common::Input::DriverResult::Success)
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

Common::Input::DriverResult Joycon_RingConProtocol::DisableRingCon()
{
    LOG_DEBUG(Input, "Disable RingCon");
    Joycon_ScopedSetBlocking sb(this);
    Common::Input::DriverResult result{Common::Input::DriverResult::Success};

    if (result == Common::Input::DriverResult::Success)
    {
        result = EnableMCU(false);
    }

    is_enabled = false;

    return result;
}

Common::Input::DriverResult Joycon_RingConProtocol::StartRingconPolling()
{
    LOG_DEBUG(Input, "Enable Ringcon");
    Joycon_ScopedSetBlocking sb(this);
    Common::Input::DriverResult result{Common::Input::DriverResult::Success};
    bool is_connected = false;

    if (result == Common::Input::DriverResult::Success)
    {
        result = IsRingConnected(is_connected);
    }
    if (result == Common::Input::DriverResult::Success && is_connected)
    {
        LOG_INFO(Input, "Ringcon detected");
        result = ConfigureRing();
    }
    if (result == Common::Input::DriverResult::Success)
    {
        is_enabled = true;
    }

    return result;
}

Common::Input::DriverResult Joycon_RingConProtocol::IsRingConnected(bool & is_connected)
{
    LOG_DEBUG(Input, "IsRingConnected");
    constexpr std::size_t max_tries = 42;
    Joycon_SubCommandResponse output{};
    std::size_t tries = 0;
    is_connected = false;

    do
    {
        const auto result = SendSubCommand(Joycon_SubCommand::GET_EXTERNAL_DEVICE_INFO, {}, output);

        if (result != Common::Input::DriverResult::Success &&
            result != Common::Input::DriverResult::Timeout)
        {
            return result;
        }

        if (tries++ >= max_tries)
        {
            return Common::Input::DriverResult::NoDeviceDetected;
        }
    } while (output.external_device_id != Joycon_ExternalDeviceId::RingController);

    is_connected = true;
    return Common::Input::DriverResult::Success;
}

Common::Input::DriverResult Joycon_RingConProtocol::ConfigureRing()
{
    LOG_DEBUG(Input, "ConfigureRing");

    static constexpr std::array<u8, 37> ring_config{
        0x06, 0x03, 0x25, 0x06, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x16, 0xED, 0x34, 0x36,
        0x00, 0x00, 0x00, 0x0A, 0x64, 0x0B, 0xE6, 0xA9, 0x22, 0x00, 0x00, 0x04, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0xA8, 0xE1, 0x34, 0x36};

    const Common::Input::DriverResult result = SendSubCommand(Joycon_SubCommand::SET_EXTERNAL_FORMAT_CONFIG, ring_config);

    if (result != Common::Input::DriverResult::Success)
    {
        return result;
    }

    static constexpr std::array<u8, 4> ringcon_data{0x04, 0x01, 0x01, 0x02};
    return SendSubCommand(Joycon_SubCommand::ENABLE_EXTERNAL_POLLING, ringcon_data);
}

bool Joycon_RingConProtocol::IsEnabled() const
{
    return is_enabled;
}
