// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <SDL3/SDL_hidapi.h>
#include <array>
#include <span>
#include <thread>

#include "input_engine.h"

using Joycon_SerialNumber = std::array<u8, 15>;
struct Joycon_Battery;
struct Joycon_Color;
struct Joycon_MotionData;
struct Joycon_TagInfo;
enum class Joycon_ControllerType : u8;
enum class Joycon_IrsResolution;
class JoyconDriver;

class Joycons final : public InputEngine
{
public:
    explicit Joycons(const std::string & input_engine_);

    ~Joycons();

    bool IsVibrationEnabled(const PadIdentifier & identifier) override;
    InputDriverResult SetVibration(const PadIdentifier & identifier, const VibrationStatus & vibration) override;

    InputDriverResult SetLeds(const PadIdentifier & identifier, const LedStatus & led_status) override;

    InputDriverResult SetCameraFormat(const PadIdentifier & identifier, InputCameraFormat camera_format) override;

    InputNfcState SupportsNfc(const PadIdentifier & identifier) const override;
    InputNfcState StartNfcPolling(const PadIdentifier & identifier) override;
    InputNfcState StopNfcPolling(const PadIdentifier & identifier) override;
    InputNfcState ReadAmiiboData(const PadIdentifier & identifier, std::vector<u8> & out_data) override;
    InputNfcState WriteNfcData(const PadIdentifier & identifier, const std::vector<u8> & data) override;
    InputNfcState ReadMifareData(const PadIdentifier & identifier, const InputMifareRequest & request, InputMifareRequest & out_data) override;
    InputNfcState WriteMifareData(const PadIdentifier & identifier, const InputMifareRequest & request) override;

    InputDriverResult SetPollingMode(const PadIdentifier & identifier, const InputPollingMode polling_mode) override;

    /// Used for automapping features
    std::vector<Common::ParamPackage> GetInputDevices() const override;
    ButtonMapping GetButtonMappingForDevice(const IParamPackage & params) override;
    AnalogMapping GetAnalogMappingForDevice(const IParamPackage & params) override;
    MotionMapping GetMotionMappingForDevice(const IParamPackage & params) override;
    ButtonNames GetUIName(const IParamPackage & params) const override;

private:
    static constexpr std::size_t MaxSupportedControllers = 8;

    /// For shutting down, clear all data, join all threads, release usb devices
    void Reset();

    /// Registers controllers, clears all data and starts the scan thread
    void Setup();

    /// Actively searches for new devices
    void ScanThread(std::stop_token stop_token);

    /// Returns true if device is valid and not registered
    bool IsDeviceNew(SDL_hid_device_info * device_info) const;

    /// Tries to connect to the new device
    void RegisterNewDevice(SDL_hid_device_info * device_info);

    /// Returns the next free handle
    std::shared_ptr<JoyconDriver> GetNextFreeHandle(Joycon_ControllerType type) const;

    void OnBatteryUpdate(std::size_t port, Joycon_ControllerType type, Joycon_Battery value);
    void OnColorUpdate(std::size_t port, Joycon_ControllerType type, const Joycon_Color & value);
    void OnButtonUpdate(std::size_t port, Joycon_ControllerType type, int id, bool value);
    void OnStickUpdate(std::size_t port, Joycon_ControllerType type, int id, f32 value);
    void OnMotionUpdate(std::size_t port, Joycon_ControllerType type, int id, const Joycon_MotionData & value);
    void OnRingConUpdate(f32 ring_data);
    void OnAmiiboUpdate(std::size_t port, Joycon_ControllerType type, const Joycon_TagInfo & amiibo_data);
    void OnCameraUpdate(std::size_t port, const std::vector<u8> & camera_data, Joycon_IrsResolution format);

    /// Returns a JoyconHandle corresponding to a PadIdentifier
    std::shared_ptr<JoyconDriver> GetHandle(PadIdentifier identifier) const;

    /// Returns a PadIdentifier corresponding to the port number and joycon type
    PadIdentifier GetIdentifier(std::size_t port, Joycon_ControllerType type) const;

    /// Returns a ParamPackage corresponding to the port number and joycon type
    Common::ParamPackage GetParamPackage(std::size_t port, Joycon_ControllerType type) const;

    std::string JoyconName(std::size_t port) const;

    ButtonNames GetUIButtonName(const IParamPackage & params) const;

    /// Returns the name of the device in text format
    std::string JoyconName(Joycon_ControllerType type) const;

    InputNfcState TranslateDriverResult(InputDriverResult result) const;

    std::jthread scan_thread;

    // Joycon types are split by type to ease supporting dualjoycon configurations
    std::array<std::shared_ptr<JoyconDriver>, MaxSupportedControllers> left_joycons{};
    std::array<std::shared_ptr<JoyconDriver>, MaxSupportedControllers> right_joycons{};
    std::array<std::shared_ptr<JoyconDriver>, MaxSupportedControllers> pro_controller{};
};
