// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <memory>
#include <span>
#include <vector>

#include "device_interface.h"
#include "joycon/joycon_types.h"
#include "yuzu_common/common_types.h"

class JoyconCommonProtocol
{
public:
    explicit JoyconCommonProtocol(std::shared_ptr<JoyconHandle> hidapi_handle_);

    void SetBlocking();

    void SetNonBlocking();

    InputDriverResult GetDeviceType(Joycon_ControllerType & controller_type);

    InputDriverResult CheckDeviceAccess(SDL_hid_device_info * device);

    InputDriverResult SetReportMode(Joycon_ReportMode report_mode);

    InputDriverResult SendRawData(std::span<const u8> buffer);

    template <typename Output>
        requires std::is_trivially_copyable_v<Output>
    InputDriverResult SendData(const Output & output)
    {
        std::array<u8, sizeof(Output)> buffer;
        std::memcpy(buffer.data(), &output, sizeof(Output));
        return SendRawData(buffer);
    }

    InputDriverResult GetSubCommandResponse(Joycon_SubCommand sub_command, Joycon_SubCommandResponse & output);

    InputDriverResult SendSubCommand(Joycon_SubCommand sc, std::span<const u8> buffer, Joycon_SubCommandResponse & output);

    InputDriverResult SendSubCommand(Joycon_SubCommand sc, std::span<const u8> buffer);

    InputDriverResult SendMCUCommand(Joycon_SubCommand sc, std::span<const u8> buffer);

    InputDriverResult SendVibrationReport(std::span<const u8> buffer);

    InputDriverResult ReadRawSPI(Joycon_SpiAddress addr, std::span<u8> output);

    template <typename Output>
        requires std::is_trivially_copyable_v<Output>
    InputDriverResult ReadSPI(Joycon_SpiAddress addr, Output & output)
    {
        std::array<u8, sizeof(Output)> buffer;
        output = {};

        const InputDriverResult result = ReadRawSPI(addr, buffer);
        if (result != InputDriverResult::Success)
        {
            return result;
        }

        std::memcpy(&output, buffer.data(), sizeof(Output));
        return InputDriverResult::Success;
    }

    InputDriverResult EnableMCU(bool enable);

    InputDriverResult ConfigureMCU(const Joycon_MCUConfig & config);

    InputDriverResult GetMCUDataResponse(Joycon_ReportMode report_mode_, Joycon_MCUCommandResponse & output);

    InputDriverResult SendMCUData(Joycon_ReportMode report_mode, Joycon_MCUSubCommand sc, std::span<const u8> buffer, Joycon_MCUCommandResponse & output);

    InputDriverResult WaitSetMCUMode(Joycon_ReportMode report_mode, Joycon_MCUMode mode);

    u8 CalculateMCU_CRC8(u8 * buffer, u8 size) const;

private:
    u8 GetCounter();

    std::shared_ptr<JoyconHandle> m_hidapiHandle;
};

class Joycon_ScopedSetBlocking
{
public:
    explicit Joycon_ScopedSetBlocking(JoyconCommonProtocol * self) :
        m_self{self}
    {
        m_self->SetBlocking();
    }

    ~Joycon_ScopedSetBlocking()
    {
        m_self->SetNonBlocking();
    }

private:
    JoyconCommonProtocol * m_self{};
};
