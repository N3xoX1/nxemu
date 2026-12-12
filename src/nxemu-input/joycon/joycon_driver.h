// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <thread>

#include "device_interface.h"
#include "joycon/joycon_types.h"
#include "yuzu_common/threadsafe_queue.h"

class Joycon_CalibrationProtocol;
class Joycon_GenericProtocol;
class Joycon_IrsProtocol;
class Joycon_NfcProtocol;
class JoyconPoller;
class Joycon_RingConProtocol;
class Joycon_RumbleProtocol;

class JoyconDriver final
{
public:
    explicit JoyconDriver(std::size_t port_);

    ~JoyconDriver();

    InputDriverResult RequestDeviceAccess(SDL_hid_device_info * device_info);
    InputDriverResult InitializeDevice();
    void Stop();

    bool IsConnected() const;
    bool IsVibrationEnabled() const;

    Joycon_FirmwareVersion GetDeviceVersion() const;
    Joycon_Color GetDeviceColor() const;
    std::size_t GetDevicePort() const;
    Joycon_ControllerType GetDeviceType() const;
    Joycon_ControllerType GetHandleDeviceType() const;
    Joycon_SerialNumber GetSerialNumber() const;
    Joycon_SerialNumber GetHandleSerialNumber() const;

    InputDriverResult SetVibration(const Joycon_VibrationValue & vibration);
    InputDriverResult SetLedConfig(u8 led_pattern);
    InputDriverResult SetIrsConfig(Joycon_IrsMode mode_, Joycon_IrsResolution format_);
    InputDriverResult SetPassiveMode();
    InputDriverResult SetActiveMode();
    InputDriverResult SetIrMode();
    InputDriverResult SetNfcMode();
    InputDriverResult SetRingConMode();
    InputDriverResult StartNfcPolling();
    InputDriverResult StopNfcPolling();
    InputDriverResult ReadAmiiboData(std::vector<u8> & out_data);
    InputDriverResult WriteNfcData(std::span<const u8> data);
    InputDriverResult ReadMifareData(std::span<const Joycon_MifareReadChunk> request, std::span<Joycon_MifareReadData> out_data);
    InputDriverResult WriteMifareData(std::span<const Joycon_MifareWriteChunk> request);

    void SetCallbacks(const JoyconCallbacks & callbacks);

    // Returns device type from hidapi handle
    static InputDriverResult GetDeviceType(SDL_hid_device_info * device_info, Joycon_ControllerType & controller_type);

    // Returns serial number from hidapi handle
    static InputDriverResult GetSerialNumber(SDL_hid_device_info * device_info, Joycon_SerialNumber & serial_number);

private:
    struct SupportedFeatures
    {
        bool passive{};
        bool hidbus{};
        bool irs{};
        bool motion{};
        bool nfc{};
        bool vibration{};
    };

    /// Main thread, actively request new data from the handle
    void InputThread(std::stop_token stop_token);

    /// Called every time a valid package arrives
    void OnNewData(std::span<u8> buffer);

    /// Updates device configuration to enable or disable features
    InputDriverResult SetPollingMode();

    /// Returns true if input thread is valid and doesn't need to be stopped
    bool IsInputThreadValid() const;

    /// Returns true if the data should be interpreted. Otherwise the error counter is incremented
    bool IsPayloadCorrect(int status, std::span<const u8> buffer);

    /// Returns a list of supported features that can be enabled on this device
    SupportedFeatures GetSupportedFeatures();

    // Protocol Features
    std::unique_ptr<Joycon_CalibrationProtocol> m_calibrationProtocol;
    std::unique_ptr<Joycon_GenericProtocol> m_genericProtocol;
    std::unique_ptr<Joycon_IrsProtocol> m_irsProtocol;
    std::unique_ptr<Joycon_NfcProtocol> m_nfcProtocol;
    std::unique_ptr<JoyconPoller> m_joyconPoller;
    std::unique_ptr<Joycon_RingConProtocol> m_ringProtocol;
    std::unique_ptr<Joycon_RumbleProtocol> m_rumbleProtocol;

    // Connection status
    std::atomic<bool> m_isConnected{};
    u64 m_deltaTime;
    std::size_t m_errorCounter{};
    std::shared_ptr<JoyconHandle> m_hidapiHandle;
    std::chrono::time_point<std::chrono::steady_clock> m_lastUpdate;

    // External device status
    bool m_starlinkConnected{};
    bool m_ringConnected{};
    bool m_amiiboDetected{};
    bool m_isRingDisabledByIrs{};

    // Hardware configuration
    u8 m_leds{};
    Joycon_ReportMode m_mode{};
    bool m_inputOnlyDevice{};
    bool m_passiveEnabled{};   // Low power mode, Ideal for multiple controllers at the same time
    bool m_hidbusEnabled{};    // External device support
    bool m_irsEnabled{};       // Infrared camera input
    bool m_motionEnabled{};    // Enables motion input
    bool m_nfcEnabled{};       // Enables Amiibo detection
    bool m_vibrationEnabled{}; // Allows vibrations

    // Calibration data
    Joycon_GyroSensitivity m_gyroSensitivity{};
    Joycon_GyroPerformance m_gyroPerformance{};
    Joycon_AccelerometerSensitivity m_accelerometerSensitivity{};
    Joycon_AccelerometerPerformance m_accelerometerPerformance{};
    Joycon_StickCalibration m_leftStickCalibration{};
    Joycon_StickCalibration m_rightStickCalibration{};
    Joycon_MotionCalibration m_motionCalibration{};
    Joycon_RingCalibration m_ringCalibration{};

    // Fixed joycon info
    Joycon_FirmwareVersion m_version{};
    Joycon_Color m_color{};
    std::size_t m_port{};
    Joycon_ControllerType m_deviceType{};       // Device type reported by controller
    Joycon_ControllerType m_handleDeviceType{}; // Device type reported by hidapi
    Joycon_SerialNumber m_serialNumber{};       // Serial number reported by controller
    Joycon_SerialNumber m_handleSerialNumber{}; // Serial number type reported by hidapi
    SupportedFeatures m_supportedFeatures{};

    /// Queue of vibration request to controllers
    InputDriverResult m_lastVibrationResult{InputDriverResult::Success};
    Common::SPSCQueue<Joycon_VibrationValue> m_vibrationQueue;

    // Thread related
    mutable std::mutex m_mutex;
    std::jthread m_inputThread;
    bool m_inputThreadRunning{};
    bool m_disableInputThread{};
};
