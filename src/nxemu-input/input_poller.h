// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "device_interface.h"
#include <memory>

class InputEngine;

class OutputFactory final : public DeviceFactory<OutputDevice>
{
public:
    explicit OutputFactory(std::shared_ptr<InputEngine> input_engine_);
    std::unique_ptr<OutputDevice> Create(const Common::ParamPackage & params) override;

private:
    std::shared_ptr<InputEngine> m_inputEngine;
};

class InputFactory final : public DeviceFactory<InputDevice>
{
public:
    explicit InputFactory(std::shared_ptr<InputEngine> input_engine_);
    std::unique_ptr<InputDevice> Create(const Common::ParamPackage & params) override;

private:
    std::unique_ptr<InputDevice> CreateButtonDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateHatButtonDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateStickDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateAnalogDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateTriggerDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateTouchDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateBatteryDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateColorDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateMotionDevice(Common::ParamPackage params);
    std::unique_ptr<InputDevice> CreateCameraDevice(const Common::ParamPackage & params);
    std::unique_ptr<InputDevice> CreateNfcDevice(const Common::ParamPackage & params);

    std::shared_ptr<InputEngine> m_inputEngine;
};
