// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "joycon/joycon_driver.h"
#include "device_interface.h"
#include "joycon/calibration.h"
#include "joycon/generic_functions.h"
#include "joycon/irs.h"
#include "joycon/nfc.h"
#include "joycon/poller.h"
#include "joycon/ringcon.h"
#include "joycon/rumble.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/scope_exit.h"
#include "yuzu_common/swap.h"
#include "yuzu_common/thread.h"

JoyconDriver::JoyconDriver(std::size_t port_) :
    m_port{port_}
{
    m_hidapiHandle = std::make_shared<JoyconHandle>();
}

JoyconDriver::~JoyconDriver()
{
    Stop();
}

void JoyconDriver::Stop()
{
    m_isConnected = false;
    m_inputThread = {};
}

InputDriverResult JoyconDriver::RequestDeviceAccess(SDL_hid_device_info * device_info)
{
    std::scoped_lock lock{m_mutex};

    m_handleDeviceType = Joycon_ControllerType::None;
    GetDeviceType(device_info, m_handleDeviceType);
    if (m_handleDeviceType == Joycon_ControllerType::None)
    {
        return InputDriverResult::UnsupportedControllerType;
    }

    m_hidapiHandle->handle = SDL_hid_open(device_info->vendor_id, device_info->product_id, device_info->serial_number);
    std::memcpy(&m_handleSerialNumber, device_info->serial_number, 15);
    if (!m_hidapiHandle->handle)
    {
        LOG_ERROR(Input, "Yuzu can't gain access to this device: ID {:04X}:{:04X}.", device_info->vendor_id, device_info->product_id);
        return InputDriverResult::HandleInUse;
    }
    SDL_hid_set_nonblocking(m_hidapiHandle->handle, 1);
    return InputDriverResult::Success;
}

InputDriverResult JoyconDriver::InitializeDevice()
{
    if (!m_hidapiHandle->handle)
    {
        return InputDriverResult::InvalidHandle;
    }
    std::scoped_lock lock{m_mutex};
    m_disableInputThread = true;

    // Reset Counters
    m_errorCounter = 0;
    m_hidapiHandle->packet_counter = 0;

    // Reset external device status
    m_starlinkConnected = false;
    m_ringConnected = false;
    m_amiiboDetected = false;

    // Set HW default configuration
    m_vibrationEnabled = true;
    m_motionEnabled = true;
    m_hidbusEnabled = false;
    m_nfcEnabled = false;
    m_passiveEnabled = false;
    m_irsEnabled = false;
    m_inputOnlyDevice = false;
    m_gyroSensitivity = Joycon_GyroSensitivity::DPS2000;
    m_gyroPerformance = Joycon_GyroPerformance::HZ833;
    m_accelerometerSensitivity = Joycon_AccelerometerSensitivity::G8;
    m_accelerometerPerformance = Joycon_AccelerometerPerformance::HZ100;

    // Initialize HW Protocols
    m_calibrationProtocol = std::make_unique<Joycon_CalibrationProtocol>(m_hidapiHandle);
    m_genericProtocol = std::make_unique<Joycon_GenericProtocol>(m_hidapiHandle);
    m_irsProtocol = std::make_unique<Joycon_IrsProtocol>(m_hidapiHandle);
    m_nfcProtocol = std::make_unique<Joycon_NfcProtocol>(m_hidapiHandle);
    m_ringProtocol = std::make_unique<Joycon_RingConProtocol>(m_hidapiHandle);
    m_rumbleProtocol = std::make_unique<Joycon_RumbleProtocol>(m_hidapiHandle);

    // Get fixed joycon info
    if (m_genericProtocol->GetVersionNumber(m_version) != InputDriverResult::Success)
    {
        // If this command fails the device doesn't accept configuration commands
        m_inputOnlyDevice = true;
    }

    if (!m_inputOnlyDevice)
    {
        m_genericProtocol->SetLowPowerMode(false);
        m_genericProtocol->GetColor(m_color);
        if (m_handleDeviceType == Joycon_ControllerType::Pro)
        {
            // Some 3rd party controllers aren't pro controllers
            m_genericProtocol->GetControllerType(m_deviceType);
        }
        else
        {
            m_deviceType = m_handleDeviceType;
        }
        m_genericProtocol->GetSerialNumber(m_serialNumber);
    }

    m_supportedFeatures = GetSupportedFeatures();

    // Get Calibration data
    m_calibrationProtocol->GetLeftStickCalibration(m_leftStickCalibration);
    m_calibrationProtocol->GetRightStickCalibration(m_rightStickCalibration);
    m_calibrationProtocol->GetImuCalibration(m_motionCalibration);

    // Set led status
    m_genericProtocol->SetLedBlinkPattern(static_cast<u8>(1 + m_port));

    // Apply HW configuration
    SetPollingMode();

    // Initialize joycon poller
    m_joyconPoller = std::make_unique<JoyconPoller>(m_deviceType, m_leftStickCalibration, m_rightStickCalibration, m_motionCalibration);

    // Start polling for data
    m_isConnected = true;
    if (!m_inputThreadRunning)
    {
        m_inputThread = std::jthread([this](std::stop_token stop_token) { InputThread(stop_token); });
    }

    m_disableInputThread = false;
    return InputDriverResult::Success;
}

void JoyconDriver::InputThread(std::stop_token stop_token)
{
    LOG_INFO(Input, "Joycon Adapter input thread started");
    Common::SetCurrentThreadName("JoyconInput");
    m_inputThreadRunning = true;

    // Max update rate is 5ms, ensure we are always able to read a bit faster
    constexpr int JOYCON_INPUT_POLL_MS = 3;
    std::vector<u8> buffer(JOYCON_MAX_BUFFER_SIZE);

    while (!stop_token.stop_requested())
    {
        int status = 0;

        if (!IsInputThreadValid())
        {
            m_inputThread.request_stop();
            continue;
        }

        // By disabling the input thread we can ensure custom commands will succeed as no package is
        // skipped
        if (!m_disableInputThread)
        {
            status = SDL_hid_read_timeout(m_hidapiHandle->handle, buffer.data(), buffer.size(), JOYCON_INPUT_POLL_MS);
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(JOYCON_INPUT_POLL_MS));
        }

        if (IsPayloadCorrect(status, buffer))
        {
            OnNewData(buffer);
        }

        if (!m_vibrationQueue.Empty())
        {
            Joycon_VibrationValue vibration_value;
            m_vibrationQueue.Pop(vibration_value);
            m_lastVibrationResult = m_rumbleProtocol->SendVibration(vibration_value);
        }

        // We can't keep up with vibrations. Start skipping.
        while (m_vibrationQueue.Size() > 6)
        {
            m_vibrationQueue.Pop();
        }

        std::this_thread::yield();
    }

    m_isConnected = false;
    m_inputThreadRunning = false;
    LOG_INFO(Input, "Joycon Adapter input thread stopped");
}

void JoyconDriver::OnNewData(std::span<u8> buffer)
{
    const Joycon_ReportMode report_mode = static_cast<Joycon_ReportMode>(buffer[0]);

    // Packages can be a little bit inconsistent. Average the delta time to provide a smoother
    // motion experience
    switch (report_mode)
    {
    case Joycon_ReportMode::STANDARD_FULL_60HZ:
    case Joycon_ReportMode::NFC_IR_MODE_60HZ:
    case Joycon_ReportMode::SIMPLE_HID_MODE:
    {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const u64 new_delta_time = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(now - m_lastUpdate).count());
        m_deltaTime = ((m_deltaTime * 8) + (new_delta_time * 2)) / 10;
        m_lastUpdate = now;
        m_joyconPoller->UpdateColor(m_color);
        break;
    }
    default:
        break;
    }

    const Joycon_MotionStatus motion_status{
        .is_enabled = m_motionEnabled,
        .delta_time = m_deltaTime,
        .gyro_sensitivity = m_gyroSensitivity,
        .accelerometer_sensitivity = m_accelerometerSensitivity,
    };

    // TODO: Remove this when calibration is properly loaded and not calculated
    if (m_ringConnected && report_mode == Joycon_ReportMode::STANDARD_FULL_60HZ)
    {
        Joycon_InputReportActive data{};
        memcpy(&data, buffer.data(), sizeof(Joycon_InputReportActive));
        m_calibrationProtocol->GetRingCalibration(m_ringCalibration, data.ring_input);
    }

    const Joycon_RingStatus ring_status{
        .is_enabled = m_ringConnected,
        .default_value = m_ringCalibration.default_value,
        .max_value = m_ringCalibration.max_value,
        .min_value = m_ringCalibration.min_value,
    };

    if (m_irsProtocol->IsEnabled())
    {
        m_irsProtocol->RequestImage(buffer);
        m_joyconPoller->UpdateCamera(m_irsProtocol->GetImage(), m_irsProtocol->GetIrsFormat());
    }

    if (m_nfcProtocol->IsPolling())
    {
        if (m_amiiboDetected)
        {
            if (!m_nfcProtocol->HasAmiibo())
            {
                m_joyconPoller->UpdateAmiibo({});
                m_amiiboDetected = false;
                return;
            }
        }

        if (!m_amiiboDetected)
        {
            Joycon_TagInfo tag_info;
            const InputDriverResult result = m_nfcProtocol->GetTagInfo(tag_info);
            if (result == InputDriverResult::Success)
            {
                m_joyconPoller->UpdateAmiibo(tag_info);
                m_amiiboDetected = true;
            }
        }
    }

    switch (report_mode)
    {
    case Joycon_ReportMode::STANDARD_FULL_60HZ:
        m_joyconPoller->ReadActiveMode(buffer, motion_status, ring_status);
        break;
    case Joycon_ReportMode::NFC_IR_MODE_60HZ:
        m_joyconPoller->ReadNfcIRMode(buffer, motion_status);
        break;
    case Joycon_ReportMode::SIMPLE_HID_MODE:
        m_joyconPoller->ReadPassiveMode(buffer);
        break;
    case Joycon_ReportMode::SUBCMD_REPLY:
        LOG_DEBUG(Input, "Unhandled command reply");
        break;
    default:
        LOG_ERROR(Input, "Report mode not Implemented {}", report_mode);
        break;
    }
}

InputDriverResult JoyconDriver::SetPollingMode()
{
    SCOPE_EXIT
    {
        m_disableInputThread = false;
    };
    m_disableInputThread = true;

    m_rumbleProtocol->EnableRumble(m_vibrationEnabled && m_supportedFeatures.vibration);

    if (m_motionEnabled && m_supportedFeatures.motion)
    {
        m_genericProtocol->EnableImu(true);
        m_genericProtocol->SetImuConfig(m_gyroSensitivity, m_gyroPerformance, m_accelerometerSensitivity, m_accelerometerPerformance);
    }
    else
    {
        m_genericProtocol->EnableImu(false);
    }

    if (m_inputOnlyDevice)
    {
        return InputDriverResult::NotSupported;
    }

    if (m_irsProtocol->IsEnabled())
    {
        m_irsProtocol->DisableIrs();
    }

    if (m_nfcProtocol->IsEnabled())
    {
        m_amiiboDetected = false;
        m_nfcProtocol->DisableNfc();
    }

    if (m_ringProtocol->IsEnabled())
    {
        m_ringConnected = false;
        m_ringProtocol->DisableRingCon();
    }

    if (m_irsEnabled && m_supportedFeatures.irs)
    {
        InputDriverResult result = m_irsProtocol->EnableIrs();
        if (result == InputDriverResult::Success)
        {
            return result;
        }
        m_irsProtocol->DisableIrs();
        LOG_ERROR(Input, "Error enabling IRS");
        return result;
    }

    if (m_nfcEnabled && m_supportedFeatures.nfc)
    {
        InputDriverResult result = m_nfcProtocol->EnableNfc();
        if (result == InputDriverResult::Success)
        {
            return result;
        }
        m_nfcProtocol->DisableNfc();
        LOG_ERROR(Input, "Error enabling NFC");
        return result;
    }

    if (m_hidbusEnabled && m_supportedFeatures.hidbus)
    {
        InputDriverResult result = m_ringProtocol->EnableRingCon();
        if (result == InputDriverResult::Success)
        {
            result = m_ringProtocol->StartRingconPolling();
        }
        if (result == InputDriverResult::Success)
        {
            m_ringConnected = true;
            return result;
        }
        m_ringConnected = false;
        m_ringProtocol->DisableRingCon();
        LOG_ERROR(Input, "Error enabling Ringcon");
        return result;
    }

    if (m_passiveEnabled && m_supportedFeatures.passive)
    {
        const InputDriverResult result = m_genericProtocol->EnablePassiveMode();
        if (result == InputDriverResult::Success)
        {
            return result;
        }
        LOG_ERROR(Input, "Error enabling passive mode");
    }

    // Default Mode
    const InputDriverResult result = m_genericProtocol->EnableActiveMode();
    if (result != InputDriverResult::Success)
    {
        LOG_ERROR(Input, "Error enabling active mode");
    }
    // Switch calls this function after enabling active mode
    m_genericProtocol->TriggersElapsed();

    return result;
}

JoyconDriver::SupportedFeatures JoyconDriver::GetSupportedFeatures()
{
    SupportedFeatures features{
        .passive = true,
        .motion = true,
        .vibration = true,
    };

    if (m_inputOnlyDevice)
    {
        return features;
    }

    if (m_deviceType == Joycon_ControllerType::Right)
    {
        features.nfc = true;
        features.irs = true;
        features.hidbus = true;
    }

    if (m_deviceType == Joycon_ControllerType::Pro)
    {
        features.nfc = true;
    }
    return features;
}

bool JoyconDriver::IsInputThreadValid() const
{
    if (!m_isConnected.load())
    {
        return false;
    }
    if (m_hidapiHandle->handle == nullptr)
    {
        return false;
    }
    // Controller is not responding. Terminate connection
    if (m_errorCounter > JOYCON_MAX_ERROR_COUNT)
    {
        return false;
    }
    return true;
}

bool JoyconDriver::IsPayloadCorrect(int status, std::span<const u8> buffer)
{
    if (status <= -1)
    {
        m_errorCounter++;
        return false;
    }
    // There's no new data
    if (status == 0)
    {
        return false;
    }
    // No reply ever starts with zero
    if (buffer[0] == 0x00)
    {
        m_errorCounter++;
        return false;
    }
    m_errorCounter = 0;
    return true;
}

InputDriverResult JoyconDriver::SetVibration(const Joycon_VibrationValue & vibration)
{
    std::scoped_lock lock{m_mutex};
    if (m_disableInputThread)
    {
        return InputDriverResult::HandleInUse;
    }
    m_vibrationQueue.Push(vibration);
    return m_lastVibrationResult;
}

InputDriverResult JoyconDriver::SetLedConfig(u8 led_pattern)
{
    std::scoped_lock lock{m_mutex};
    if (m_disableInputThread)
    {
        return InputDriverResult::HandleInUse;
    }
    return m_genericProtocol->SetLedPattern(led_pattern);
}

InputDriverResult JoyconDriver::SetIrsConfig(Joycon_IrsMode mode_, Joycon_IrsResolution format_)
{
    std::scoped_lock lock{m_mutex};
    if (m_disableInputThread)
    {
        return InputDriverResult::HandleInUse;
    }
    m_disableInputThread = true;
    const InputDriverResult result = m_irsProtocol->SetIrsConfig(mode_, format_);
    m_disableInputThread = false;
    return result;
}

InputDriverResult JoyconDriver::SetPassiveMode()
{
    std::scoped_lock lock{m_mutex};
    m_motionEnabled = false;
    m_hidbusEnabled = false;
    m_nfcEnabled = false;
    m_passiveEnabled = true;
    m_irsEnabled = false;
    return SetPollingMode();
}

InputDriverResult JoyconDriver::SetActiveMode()
{
    if (m_isRingDisabledByIrs)
    {
        m_isRingDisabledByIrs = false;
        SetActiveMode();
        return SetRingConMode();
    }

    std::scoped_lock lock{m_mutex};
    m_motionEnabled = true;
    m_hidbusEnabled = false;
    m_nfcEnabled = false;
    m_passiveEnabled = false;
    m_irsEnabled = false;
    return SetPollingMode();
}

InputDriverResult JoyconDriver::SetIrMode()
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.irs)
    {
        return InputDriverResult::NotSupported;
    }

    if (m_ringConnected)
    {
        m_isRingDisabledByIrs = true;
    }

    m_motionEnabled = false;
    m_hidbusEnabled = false;
    m_nfcEnabled = false;
    m_passiveEnabled = false;
    m_irsEnabled = true;
    return SetPollingMode();
}

InputDriverResult JoyconDriver::SetNfcMode()
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.nfc)
    {
        return InputDriverResult::NotSupported;
    }

    m_motionEnabled = true;
    m_hidbusEnabled = false;
    m_nfcEnabled = true;
    m_passiveEnabled = false;
    m_irsEnabled = false;
    return SetPollingMode();
}

InputDriverResult JoyconDriver::SetRingConMode()
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.hidbus)
    {
        return InputDriverResult::NotSupported;
    }

    m_motionEnabled = true;
    m_hidbusEnabled = true;
    m_nfcEnabled = false;
    m_passiveEnabled = false;
    m_irsEnabled = false;

    const InputDriverResult result = SetPollingMode();

    if (!m_ringConnected)
    {
        return InputDriverResult::NoDeviceDetected;
    }

    return result;
}

InputDriverResult JoyconDriver::StartNfcPolling()
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.nfc)
    {
        return InputDriverResult::NotSupported;
    }
    if (!m_nfcProtocol->IsEnabled())
    {
        return InputDriverResult::Disabled;
    }

    m_disableInputThread = true;
    const InputDriverResult result = m_nfcProtocol->StartNFCPollingMode();
    m_disableInputThread = false;

    return result;
}

InputDriverResult JoyconDriver::StopNfcPolling()
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.nfc)
    {
        return InputDriverResult::NotSupported;
    }
    if (!m_nfcProtocol->IsEnabled())
    {
        return InputDriverResult::Disabled;
    }

    m_disableInputThread = true;
    const InputDriverResult result = m_nfcProtocol->StopNFCPollingMode();
    m_disableInputThread = false;

    if (m_amiiboDetected)
    {
        m_amiiboDetected = false;
        m_joyconPoller->UpdateAmiibo({});
    }

    return result;
}

InputDriverResult JoyconDriver::ReadAmiiboData(std::vector<u8> & out_data)
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.nfc)
    {
        return InputDriverResult::NotSupported;
    }
    if (!m_nfcProtocol->IsEnabled())
    {
        return InputDriverResult::Disabled;
    }
    if (!m_amiiboDetected)
    {
        return InputDriverResult::ErrorWritingData;
    }

    out_data.resize(0x21C);
    m_disableInputThread = true;
    const InputDriverResult result = m_nfcProtocol->ReadAmiibo(out_data);
    m_disableInputThread = false;

    return result;
}

InputDriverResult JoyconDriver::WriteNfcData(std::span<const u8> data)
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.nfc)
    {
        return InputDriverResult::NotSupported;
    }
    if (!m_nfcProtocol->IsEnabled())
    {
        return InputDriverResult::Disabled;
    }
    if (!m_amiiboDetected)
    {
        return InputDriverResult::ErrorWritingData;
    }

    m_disableInputThread = true;
    const InputDriverResult result = m_nfcProtocol->WriteAmiibo(data);
    m_disableInputThread = false;

    return result;
}

InputDriverResult JoyconDriver::ReadMifareData(std::span<const Joycon_MifareReadChunk> data, std::span<Joycon_MifareReadData> out_data)
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.nfc)
    {
        return InputDriverResult::NotSupported;
    }
    if (!m_nfcProtocol->IsEnabled())
    {
        return InputDriverResult::Disabled;
    }
    if (!m_amiiboDetected)
    {
        return InputDriverResult::ErrorWritingData;
    }

    m_disableInputThread = true;
    const InputDriverResult result = m_nfcProtocol->ReadMifare(data, out_data);
    m_disableInputThread = false;

    return result;
}

InputDriverResult JoyconDriver::WriteMifareData(std::span<const Joycon_MifareWriteChunk> data)
{
    std::scoped_lock lock{m_mutex};

    if (!m_supportedFeatures.nfc)
    {
        return InputDriverResult::NotSupported;
    }
    if (!m_nfcProtocol->IsEnabled())
    {
        return InputDriverResult::Disabled;
    }
    if (!m_amiiboDetected)
    {
        return InputDriverResult::ErrorWritingData;
    }

    m_disableInputThread = true;
    const InputDriverResult result = m_nfcProtocol->WriteMifare(data);
    m_disableInputThread = false;

    return result;
}

bool JoyconDriver::IsConnected() const
{
    std::scoped_lock lock{m_mutex};
    return m_isConnected.load();
}

bool JoyconDriver::IsVibrationEnabled() const
{
    std::scoped_lock lock{m_mutex};
    return m_vibrationEnabled;
}

Joycon_FirmwareVersion JoyconDriver::GetDeviceVersion() const
{
    std::scoped_lock lock{m_mutex};
    return m_version;
}

Joycon_Color JoyconDriver::GetDeviceColor() const
{
    std::scoped_lock lock{m_mutex};
    return m_color;
}

std::size_t JoyconDriver::GetDevicePort() const
{
    std::scoped_lock lock{m_mutex};
    return m_port;
}

Joycon_ControllerType JoyconDriver::GetDeviceType() const
{
    std::scoped_lock lock{m_mutex};
    return m_deviceType;
}

Joycon_ControllerType JoyconDriver::GetHandleDeviceType() const
{
    std::scoped_lock lock{m_mutex};
    return m_handleDeviceType;
}

Joycon_SerialNumber JoyconDriver::GetSerialNumber() const
{
    std::scoped_lock lock{m_mutex};
    return m_serialNumber;
}

Joycon_SerialNumber JoyconDriver::GetHandleSerialNumber() const
{
    std::scoped_lock lock{m_mutex};
    return m_handleSerialNumber;
}

void JoyconDriver::SetCallbacks(const JoyconCallbacks & callbacks)
{
    m_joyconPoller->SetCallbacks(callbacks);
}

InputDriverResult JoyconDriver::GetDeviceType(SDL_hid_device_info * device_info, Joycon_ControllerType & controller_type)
{
    static constexpr std::array<std::pair<u32, Joycon_ControllerType>, 6> JOYCON_SUPPORTED_DEVICES{
        std::pair<u32, Joycon_ControllerType>{0x2006, Joycon_ControllerType::Left},
        {0x2007, Joycon_ControllerType::Right},
        {0x2009, Joycon_ControllerType::Pro},
    };
    constexpr u16 NINTENDO_VENDOR_ID = 0x057e;

    controller_type = Joycon_ControllerType::None;
    if (device_info->vendor_id != NINTENDO_VENDOR_ID)
    {
        return InputDriverResult::UnsupportedControllerType;
    }

    for (const auto & [product_id, type] : JOYCON_SUPPORTED_DEVICES)
    {
        if (device_info->product_id == static_cast<u16>(product_id))
        {
            controller_type = type;
            return InputDriverResult::Success;
        }
    }
    return InputDriverResult::UnsupportedControllerType;
}

InputDriverResult JoyconDriver::GetSerialNumber(SDL_hid_device_info * device_info, Joycon_SerialNumber & serial_number)
{
    if (device_info->serial_number == nullptr)
    {
        return InputDriverResult::Unknown;
    }
    std::memcpy(&serial_number, device_info->serial_number, 15);
    return InputDriverResult::Success;
}
