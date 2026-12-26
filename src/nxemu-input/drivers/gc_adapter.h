// SPDX-FileCopyrightText: 2014 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include "common/polyfill_thread.h"
#include "input_engine.h"

struct libusb_context;
struct libusb_device;
struct libusb_device_handle;

class LibUSBContext;
class LibUSBDeviceHandle;

class GCAdapter : public InputEngine
{
public:
    explicit GCAdapter(std::string input_engine_);
    ~GCAdapter() override;

    InputDriverResult SetVibration(const PadIdentifier & identifier, const VibrationStatus & vibration) override;

    bool IsVibrationEnabled(const PadIdentifier & identifier) override;

    std::vector<Common::ParamPackage> GetInputDevices() const override;
    ButtonMapping GetButtonMappingForDevice(const IParamPackage & params) override;
    AnalogMapping GetAnalogMappingForDevice(const IParamPackage & params) override;
    ButtonNames GetUIName(const IParamPackage & params) const override;

private:
    enum class PadButton
    {
        Undefined = 0x0000,
        ButtonLeft = 0x0001,
        ButtonRight = 0x0002,
        ButtonDown = 0x0004,
        ButtonUp = 0x0008,
        TriggerZ = 0x0010,
        TriggerR = 0x0020,
        TriggerL = 0x0040,
        ButtonA = 0x0100,
        ButtonB = 0x0200,
        ButtonX = 0x0400,
        ButtonY = 0x0800,
        ButtonStart = 0x1000,
    };

    enum class PadAxes : uint8_t
    {
        StickX,
        StickY,
        SubstickX,
        SubstickY,
        TriggerLeft,
        TriggerRight,
        Undefined,
    };

    enum class ControllerTypes
    {
        None,
        Wired,
        Wireless,
    };

    struct GCController
    {
        ControllerTypes type = ControllerTypes::None;
        PadIdentifier identifier{};
        bool enable_vibration = false;
        uint8_t rumble_amplitude{};
        std::array<uint8_t, 6> axis_origin{};
        uint8_t reset_origin_counter{};
    };

    using AdapterPayload = std::array<uint8_t, 37>;

    void UpdatePadType(std::size_t port, ControllerTypes pad_type);
    void UpdateControllers(const AdapterPayload & adapter_payload);
    void UpdateStateButtons(std::size_t port, uint8_t b1, uint8_t b2);
    void UpdateStateAxes(std::size_t port, const AdapterPayload & adapter_payload);

    void AdapterInputThread(std::stop_token stop_token);

    void AdapterScanThread(std::stop_token stop_token);

    bool IsPayloadCorrect(const AdapterPayload & adapter_payload, int32_t payload_size);

    bool Setup();

    bool CheckDeviceAccess();

    bool GetGCEndpoint(libusb_device * device);

    bool DeviceConnected(std::size_t port) const;

    void Reset();

    void UpdateVibrations();

    void SendVibrations();

    ButtonNames GetUIButtonName(const IParamPackage & params) const;

    std::unique_ptr<LibUSBDeviceHandle> m_usbAdapterHandle;
    std::array<GCController, 4> m_pads;

    std::jthread m_adapterInputThread;
    std::jthread m_adapterScanThread;
    bool m_restartScanThread{};

    std::unique_ptr<LibUSBContext> m_libusbCtx;

    uint8_t m_inputEndpoint{0};
    uint8_t m_outputEndpoint{0};
    uint8_t m_inputErrorCounter{0};
    uint8_t m_outputErrorCounter{0};
    int m_vibrationCounter{0};

    bool m_rumbleEnabled{true};
    bool m_vibrationChanged{true};
};
