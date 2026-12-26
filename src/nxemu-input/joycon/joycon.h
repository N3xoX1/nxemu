// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <SDL3/SDL_hidapi.h>
#include <array>
#include <cstdint>
#include <span>
#include <thread>

#include "input_engine.h"

using Joycon_SerialNumber = std::array<uint8_t, 15>;
struct Joycon_Battery;
struct Joycon_Color;
struct Joycon_MotionData;
struct Joycon_TagInfo;
enum class Joycon_ControllerType : uint8_t;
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
    InputNfcState ReadAmiiboData(const PadIdentifier & identifier, std::vector<uint8_t> & out_data) override;
    InputNfcState WriteNfcData(const PadIdentifier & identifier, const std::vector<uint8_t> & data) override;
    InputNfcState ReadMifareData(const PadIdentifier & identifier, const InputMifareRequest & request, InputMifareRequest & out_data) override;
    InputNfcState WriteMifareData(const PadIdentifier & identifier, const InputMifareRequest & request) override;

    InputDriverResult SetPollingMode(const PadIdentifier & identifier, const InputPollingMode polling_mode) override;

    std::vector<Common::ParamPackage> GetInputDevices() const override;
    ButtonMapping GetButtonMappingForDevice(const IParamPackage & params) override;
    AnalogMapping GetAnalogMappingForDevice(const IParamPackage & params) override;
    MotionMapping GetMotionMappingForDevice(const IParamPackage & params) override;
    ButtonNames GetUIName(const IParamPackage & params) const override;

private:
    static constexpr std::size_t JOYCON_MAX_SUPPORTED_CONTROLLERS = 8;

    using JoyconHandles = std::array<std::shared_ptr<JoyconDriver>, JOYCON_MAX_SUPPORTED_CONTROLLERS>;

    void Reset();

    void Setup();

    void ScanThread(std::stop_token stop_token);

    bool IsDeviceNew(SDL_hid_device_info * device_info) const;

    void RegisterNewDevice(SDL_hid_device_info * device_info);

    std::shared_ptr<JoyconDriver> GetNextFreeHandle(Joycon_ControllerType type) const;

    void OnBatteryUpdate(std::size_t port, Joycon_ControllerType type, Joycon_Battery value);
    void OnColorUpdate(std::size_t port, Joycon_ControllerType type, const Joycon_Color & value);
    void OnButtonUpdate(std::size_t port, Joycon_ControllerType type, int id, bool value);
    void OnStickUpdate(std::size_t port, Joycon_ControllerType type, int id, float value);
    void OnMotionUpdate(std::size_t port, Joycon_ControllerType type, int id, const Joycon_MotionData & value);
    void OnRingConUpdate(float ring_data);
    void OnAmiiboUpdate(std::size_t port, Joycon_ControllerType type, const Joycon_TagInfo & amiibo_data);
    void OnCameraUpdate(std::size_t port, const std::vector<uint8_t> & camera_data, Joycon_IrsResolution format);

    std::shared_ptr<JoyconDriver> GetHandle(PadIdentifier identifier) const;

    PadIdentifier GetIdentifier(std::size_t port, Joycon_ControllerType type) const;

    Common::ParamPackage GetParamPackage(std::size_t port, Joycon_ControllerType type) const;

    std::string JoyconName(std::size_t port) const;

    ButtonNames GetUIButtonName(const IParamPackage & params) const;

    std::string JoyconName(Joycon_ControllerType type) const;

    InputNfcState TranslateDriverResult(InputDriverResult result) const;

    std::jthread m_scanThread;

    // Kept per side so a left and a right Joy-Con can pair as one controller
    JoyconHandles m_leftJoycons{};
    JoyconHandles m_rightJoycons{};
    JoyconHandles m_proController{};
};
