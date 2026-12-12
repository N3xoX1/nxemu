// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <thread>

#include "input.h"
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

    Common::Input::DriverResult RequestDeviceAccess(SDL_hid_device_info * device_info);
    Common::Input::DriverResult InitializeDevice();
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

    Common::Input::DriverResult SetVibration(const Joycon_VibrationValue & vibration);
    Common::Input::DriverResult SetLedConfig(u8 led_pattern);
    Common::Input::DriverResult SetIrsConfig(Joycon_IrsMode mode_, Joycon_IrsResolution format_);
    Common::Input::DriverResult SetPassiveMode();
    Common::Input::DriverResult SetActiveMode();
    Common::Input::DriverResult SetIrMode();
    Common::Input::DriverResult SetNfcMode();
    Common::Input::DriverResult SetRingConMode();
    Common::Input::DriverResult StartNfcPolling();
    Common::Input::DriverResult StopNfcPolling();
    Common::Input::DriverResult ReadAmiiboData(std::vector<u8> & out_data);
    Common::Input::DriverResult WriteNfcData(std::span<const u8> data);
    Common::Input::DriverResult ReadMifareData(std::span<const Joycon_MifareReadChunk> request, std::span<Joycon_MifareReadData> out_data);
    Common::Input::DriverResult WriteMifareData(std::span<const Joycon_MifareWriteChunk> request);

    void SetCallbacks(const JoyconCallbacks & callbacks);

    // Returns device type from hidapi handle
    static Common::Input::DriverResult GetDeviceType(SDL_hid_device_info * device_info, Joycon_ControllerType & controller_type);

    // Returns serial number from hidapi handle
    static Common::Input::DriverResult GetSerialNumber(SDL_hid_device_info * device_info, Joycon_SerialNumber & serial_number);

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
    Common::Input::DriverResult SetPollingMode();

    /// Returns true if input thread is valid and doesn't need to be stopped
    bool IsInputThreadValid() const;

    /// Returns true if the data should be interpreted. Otherwise the error counter is incremented
    bool IsPayloadCorrect(int status, std::span<const u8> buffer);

    /// Returns a list of supported features that can be enabled on this device
    SupportedFeatures GetSupportedFeatures();

    // Protocol Features
    std::unique_ptr<Joycon_CalibrationProtocol> calibration_protocol;
    std::unique_ptr<Joycon_GenericProtocol> generic_protocol;
    std::unique_ptr<Joycon_IrsProtocol> irs_protocol;
    std::unique_ptr<Joycon_NfcProtocol> nfc_protocol;
    std::unique_ptr<JoyconPoller> joycon_poller;
    std::unique_ptr<Joycon_RingConProtocol> ring_protocol;
    std::unique_ptr<Joycon_RumbleProtocol> rumble_protocol;

    // Connection status
    std::atomic<bool> is_connected{};
    u64 delta_time;
    std::size_t error_counter{};
    std::shared_ptr<JoyconHandle> hidapi_handle;
    std::chrono::time_point<std::chrono::steady_clock> last_update;

    // External device status
    bool starlink_connected{};
    bool ring_connected{};
    bool amiibo_detected{};
    bool is_ring_disabled_by_irs{};

    // Hardware configuration
    u8 leds{};
    Joycon_ReportMode mode{};
    bool input_only_device{};
    bool passive_enabled{};   // Low power mode, Ideal for multiple controllers at the same time
    bool hidbus_enabled{};    // External device support
    bool irs_enabled{};       // Infrared camera input
    bool motion_enabled{};    // Enables motion input
    bool nfc_enabled{};       // Enables Amiibo detection
    bool vibration_enabled{}; // Allows vibrations

    // Calibration data
    Joycon_GyroSensitivity gyro_sensitivity{};
    Joycon_GyroPerformance gyro_performance{};
    Joycon_AccelerometerSensitivity accelerometer_sensitivity{};
    Joycon_AccelerometerPerformance accelerometer_performance{};
    Joycon_JoyStickCalibration left_stick_calibration{};
    Joycon_JoyStickCalibration right_stick_calibration{};
    Joycon_MotionCalibration motion_calibration{};
    Joycon_RingCalibration ring_calibration{};

    // Fixed joycon info
    Joycon_FirmwareVersion version{};
    Joycon_Color color{};
    std::size_t port{};
    Joycon_ControllerType device_type{};        // Device type reported by controller
    Joycon_ControllerType handle_device_type{}; // Device type reported by hidapi
    Joycon_SerialNumber serial_number{};        // Serial number reported by controller
    Joycon_SerialNumber handle_serial_number{}; // Serial number type reported by hidapi
    SupportedFeatures supported_features{};

    /// Queue of vibration request to controllers
    Common::Input::DriverResult last_vibration_result{Common::Input::DriverResult::Success};
    Common::SPSCQueue<Joycon_VibrationValue> vibration_queue;

    // Thread related
    mutable std::mutex mutex;
    std::jthread input_thread;
    bool input_thread_running{};
    bool disable_input_thread{};
};
