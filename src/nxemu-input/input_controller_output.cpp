// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>

#include "input_controller.h"
#include "input_settings.h"
#include "yuzu_common/logging/log.h"

bool InputController::SetVibration(InputDeviceIndex device, const InputVibration & vibration_value)
{
    const std::size_t index = static_cast<std::size_t>(device);
    if (!m_isInitialized || index > static_cast<std::size_t>(InputDeviceIndex::Dual) || !m_outputDevices[index])
    {
        return false;
    }
    const SwitchHid_VibrationValue vibration{
        .low_amplitude = vibration_value.low_amplitude,
        .low_frequency = vibration_value.low_frequency,
        .high_amplitude = vibration_value.high_amplitude,
        .high_frequency = vibration_value.high_frequency,
    };

    // Skip duplicated vibrations
    if (index < m_lastVibrationValue.size())
    {
        if (m_lastVibrationValue[index] == vibration)
        {
            return inputSettings.vibration_enabled;
        }
        m_lastVibrationValue[index] = vibration;
    }

    if (!inputSettings.vibration_enabled)
    {
        return false;
    }

    const InputPlayer & player = inputSettings.players[m_playerIndex];
    const f32 strength = static_cast<f32>(player.vibration_strength) / 100.0f;

    if (!player.vibration_enabled)
    {
        return false;
    }

    if (!inputSettings.enable_accurate_vibrations && index < m_lastVibrationTimepoint.size())
    {
        using std::chrono::duration_cast;
        using std::chrono::milliseconds;
        using std::chrono::steady_clock;

        const steady_clock::time_point now = steady_clock::now();

        // Filter out non-zero vibrations that are within 15ms of each other.
        if ((vibration.low_amplitude != 0.0f || vibration.high_amplitude != 0.0f) && duration_cast<milliseconds>(now - m_lastVibrationTimepoint[index]) < milliseconds(15))
        {
            return false;
        }

        m_lastVibrationTimepoint[index] = now;
    }

    // Exponential amplification is too strong at low amplitudes. Switch to a linear
    // amplification if strength is set below 0.7f
    const VibrationAmplificationType type = strength > 0.7f ? VibrationAmplificationType::Exponential : VibrationAmplificationType::Linear;
    const VibrationStatus status = {
        .low_amplitude = std::min(vibration.low_amplitude * strength, 1.0f),
        .low_frequency = vibration.low_frequency,
        .high_amplitude = std::min(vibration.high_amplitude * strength, 1.0f),
        .high_frequency = vibration.high_frequency,
        .type = type,
    };

    // Send vibrations to Android's input overlay
    m_outputDevices[OUTPUT_DEVICE_ANDROID]->SetVibration(status);

    return m_outputDevices[index]->SetVibration(status) == InputDriverResult::Success;
}

bool InputController::IsVibrationEnabled(InputDeviceIndex device) const
{
    const std::size_t index = static_cast<std::size_t>(device);
    if (!m_isInitialized || !inputSettings.players[m_playerIndex].vibration_enabled)
    {
        return false;
    }
    if (index >= m_outputDevices.size() || !m_outputDevices[index])
    {
        return false;
    }
    return m_outputDevices[index]->IsVibrationEnabled();
}

InputDriverResult InputController::SetPollingMode(InputDeviceIndex device, InputPollingMode polling_mode)
{
    LOG_INFO(Input, "Set polling mode {}, device_index={}", polling_mode, static_cast<uint32_t>(device));

    if (!m_isInitialized)
    {
        return InputDriverResult::InvalidHandle;
    }

    std::unique_ptr<OutputDevice> & left_output_device = m_outputDevices[OUTPUT_DEVICE_LEFT];
    std::unique_ptr<OutputDevice> & right_output_device = m_outputDevices[OUTPUT_DEVICE_RIGHT];
    std::unique_ptr<OutputDevice> & nfc_output_device = m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC];

    if (device == InputDeviceIndex::Left)
    {
        m_controller.left_polling_mode = polling_mode;
        return left_output_device->SetPollingMode(polling_mode);
    }

    if (device == InputDeviceIndex::Right)
    {
        m_controller.right_polling_mode = polling_mode;
        const InputDriverResult virtual_nfc_result = nfc_output_device->SetPollingMode(polling_mode);
        const InputDriverResult mapped_nfc_result = right_output_device->SetPollingMode(polling_mode);

        // Restore previous state
        if (mapped_nfc_result != InputDriverResult::Success)
        {
            right_output_device->SetPollingMode(InputPollingMode::Active);
        }

        if (virtual_nfc_result == InputDriverResult::Success)
        {
            return virtual_nfc_result;
        }
        return mapped_nfc_result;
    }

    m_controller.left_polling_mode = polling_mode;
    m_controller.right_polling_mode = polling_mode;
    left_output_device->SetPollingMode(polling_mode);
    right_output_device->SetPollingMode(polling_mode);
    nfc_output_device->SetPollingMode(polling_mode);
    return InputDriverResult::Success;
}

bool InputController::SetCameraFormat(InputCameraFormat format)
{
    LOG_INFO(Input, "Set camera format {}", static_cast<uint32_t>(format));

    if (!m_isInitialized)
    {
        return false;
    }

    // Only the right Joy-Con has an IR camera
    return m_outputDevices[OUTPUT_DEVICE_RIGHT]->SetCameraFormat(format) == InputDriverResult::Success;
}

void InputController::SetLedPattern(bool led1, bool led2, bool led3, bool led4)
{
    if (!m_isInitialized)
    {
        return;
    }

    const LedStatus status = {
        .led_1 = led1,
        .led_2 = led2,
        .led_3 = led3,
        .led_4 = led4,
    };
    for (std::unique_ptr<OutputDevice> & device : m_outputDevices)
    {
        if (device)
        {
            device->SetLED(status);
        }
    }
}

InputNfcState InputController::SupportsNfc() const
{
    if (!m_isInitialized)
    {
        return InputNfcState::NotSupported;
    }
    return m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->SupportsNfc();
}

bool InputController::StartNfcPolling()
{
    if (!m_isInitialized)
    {
        return false;
    }

    const InputNfcState device_result = m_outputDevices[OUTPUT_DEVICE_RIGHT]->StartNfcPolling();
    const InputNfcState virtual_device_result = m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->StartNfcPolling();

    return device_result == InputNfcState::Success || virtual_device_result == InputNfcState::Success;
}

bool InputController::StopNfcPolling()
{
    if (!m_isInitialized)
    {
        return false;
    }

    const InputNfcState device_result = m_outputDevices[OUTPUT_DEVICE_RIGHT]->StopNfcPolling();
    const InputNfcState virtual_device_result = m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->StopNfcPolling();

    return device_result == InputNfcState::Success || virtual_device_result == InputNfcState::Success;
}

bool InputController::ReadAmiiboData(uint8_t * data, uint32_t dataSize, uint32_t & readSize)
{
    readSize = 0;
    if (!m_isInitialized)
    {
        return false;
    }

    std::vector<u8> amiibo;
    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->ReadAmiiboData(amiibo) != InputNfcState::Success &&
        m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->ReadAmiiboData(amiibo) != InputNfcState::Success)
    {
        return false;
    }

    // Report the full size so the caller can retry with a larger buffer
    readSize = static_cast<uint32_t>(amiibo.size());
    if (data == nullptr || amiibo.size() > dataSize)
    {
        return false;
    }
    std::memcpy(data, amiibo.data(), amiibo.size());
    return true;
}

bool InputController::WriteNfcData(const uint8_t * data, uint32_t dataSize)
{
    if (!m_isInitialized || data == nullptr)
    {
        return false;
    }

    const std::vector<u8> nfc_data(data, data + dataSize);
    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->SupportsNfc() != InputNfcState::NotSupported)
    {
        return m_outputDevices[OUTPUT_DEVICE_RIGHT]->WriteNfcData(nfc_data) == InputNfcState::Success;
    }
    return m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->WriteNfcData(nfc_data) == InputNfcState::Success;
}

bool InputController::ReadMifareData(const InputMifareRequest & request, InputMifareRequest & outData)
{
    if (!m_isInitialized)
    {
        return false;
    }

    InputMifareRequest out_request{};
    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->ReadMifareData(request, out_request) != InputNfcState::Success &&
        m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->ReadMifareData(request, out_request) != InputNfcState::Success)
    {
        return false;
    }
    outData = out_request;
    return true;
}

bool InputController::WriteMifareData(const InputMifareRequest & request)
{
    if (!m_isInitialized)
    {
        return false;
    }

    if (m_outputDevices[OUTPUT_DEVICE_RIGHT]->WriteMifareData(request) == InputNfcState::Success)
    {
        return true;
    }
    return m_outputDevices[OUTPUT_DEVICE_VIRTUAL_NFC]->WriteMifareData(request) == InputNfcState::Success;
}
