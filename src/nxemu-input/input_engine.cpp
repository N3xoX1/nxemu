// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input_engine.h"
#include "yuzu_common/logging/log.h"

void InputEngine::PreSetController(const PadIdentifier & identifier)
{
    std::scoped_lock lock{m_mutex};
    m_controllerList.try_emplace(identifier);
}

void InputEngine::PreSetButton(const PadIdentifier & identifier, int button)
{
    std::scoped_lock lock{m_mutex};
    ControllerData & controller = m_controllerList.at(identifier);
    controller.buttons.try_emplace(button, false);
}

void InputEngine::PreSetHatButton(const PadIdentifier & identifier, int button)
{
    std::scoped_lock lock{m_mutex};
    ControllerData & controller = m_controllerList.at(identifier);
    controller.hat_buttons.try_emplace(button, uint8_t{0});
}

void InputEngine::PreSetAxis(const PadIdentifier & identifier, int axis)
{
    std::scoped_lock lock{m_mutex};
    ControllerData & controller = m_controllerList.at(identifier);
    controller.axes.try_emplace(axis, 0.0f);
}

void InputEngine::PreSetMotion(const PadIdentifier & identifier, int motion)
{
    std::scoped_lock lock{m_mutex};
    ControllerData & controller = m_controllerList.at(identifier);
    controller.motions.try_emplace(motion);
}

void InputEngine::SetButton(const PadIdentifier & identifier, int button, bool value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.buttons.insert_or_assign(button, value);
        }
    }
    TriggerOnButtonChange(identifier, button, value);
}

void InputEngine::SetHatButton(const PadIdentifier & identifier, int button, uint8_t value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.hat_buttons.insert_or_assign(button, value);
        }
    }
    TriggerOnHatButtonChange(identifier, button, value);
}

void InputEngine::SetAxis(const PadIdentifier & identifier, int axis, float value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.axes.insert_or_assign(axis, value);
        }
    }
    TriggerOnAxisChange(identifier, axis, value);
}

void InputEngine::SetBattery(const PadIdentifier & identifier, BatteryLevel value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.battery = value;
        }
    }
    TriggerOnBatteryChange(identifier, value);
}

void InputEngine::SetColor(const PadIdentifier & identifier, InputBodyColor value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.color = value;
        }
    }
    TriggerOnColorChange(identifier, value);
}

void InputEngine::SetMotion(const PadIdentifier & identifier, int motion, const BasicMotion & value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.motions.insert_or_assign(motion, value);
        }
    }
    TriggerOnMotionChange(identifier, motion, value);
}

void InputEngine::SetCamera(const PadIdentifier & identifier, const CameraStatus & value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.camera = value;
        }
    }
    TriggerOnCameraChange(identifier, value);
}

void InputEngine::SetNfc(const PadIdentifier & identifier, const InputNfcStatus & value)
{
    {
        std::scoped_lock lock{m_mutex};
        ControllerData & controller = m_controllerList.at(identifier);
        if (!m_configuring)
        {
            controller.nfc = value;
        }
    }
    TriggerOnNfcChange(identifier, value);
}

bool InputEngine::GetButton(const PadIdentifier & identifier, int button) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return false;
    }
    const ControllerData & controller = controller_iter->second;
    const std::unordered_map<int, bool>::const_iterator button_iter = controller.buttons.find(button);
    if (button_iter == controller.buttons.cend())
    {
        LOG_ERROR(Input, "Invalid button {}", button);
        return false;
    }
    return button_iter->second;
}

bool InputEngine::GetHatButton(const PadIdentifier & identifier, int button, uint8_t direction) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return false;
    }
    const ControllerData & controller = controller_iter->second;
    const std::unordered_map<int, uint8_t>::const_iterator hat_iter = controller.hat_buttons.find(button);
    if (hat_iter == controller.hat_buttons.cend())
    {
        LOG_ERROR(Input, "Invalid hat button {}", button);
        return false;
    }
    return (hat_iter->second & direction) != 0;
}

float InputEngine::GetAxis(const PadIdentifier & identifier, int axis) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return 0.0f;
    }
    const ControllerData & controller = controller_iter->second;
    const std::unordered_map<int, float>::const_iterator axis_iter = controller.axes.find(axis);
    if (axis_iter == controller.axes.cend())
    {
        LOG_ERROR(Input, "Invalid axis {}", axis);
        return 0.0f;
    }
    return axis_iter->second;
}

BatteryLevel InputEngine::GetBattery(const PadIdentifier & identifier) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return BatteryLevel::Charging;
    }
    const ControllerData & controller = controller_iter->second;
    return controller.battery;
}

InputBodyColor InputEngine::GetColor(const PadIdentifier & identifier) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return {};
    }
    const ControllerData & controller = controller_iter->second;
    return controller.color;
}

BasicMotion InputEngine::GetMotion(const PadIdentifier & identifier, int motion) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return {};
    }
    const ControllerData & controller = controller_iter->second;
    return controller.motions.at(motion);
}

CameraStatus InputEngine::GetCamera(const PadIdentifier & identifier) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return {};
    }
    const ControllerData & controller = controller_iter->second;
    return controller.camera;
}

InputNfcStatus InputEngine::GetNfc(const PadIdentifier & identifier) const
{
    std::scoped_lock lock{m_mutex};
    const ControllerMap::const_iterator controller_iter = m_controllerList.find(identifier);
    if (controller_iter == m_controllerList.cend())
    {
        LOG_ERROR(Input, "Invalid identifier guid={}, pad={}, port={}", identifier.guid.RawString(), identifier.pad, identifier.port);
        return {.state = InputNfcState::Unknown};
    }
    const ControllerData & controller = controller_iter->second;
    return controller.nfc;
}

void InputEngine::ResetButtonState()
{
    for (const std::pair<const PadIdentifier, ControllerData> & controller : m_controllerList)
    {
        for (const std::pair<const int, bool> & button : controller.second.buttons)
        {
            SetButton(controller.first, button.first, false);
        }
        for (const std::pair<const int, uint8_t> & button : controller.second.hat_buttons)
        {
            SetHatButton(controller.first, button.first, 0);
        }
    }
}

void InputEngine::ResetAnalogState()
{
    for (const std::pair<const PadIdentifier, ControllerData> & controller : m_controllerList)
    {
        for (const std::pair<const int, float> & axis : controller.second.axes)
        {
            SetAxis(controller.first, axis.first, 0.0);
        }
    }
}

void InputEngine::TriggerOnButtonChange(const PadIdentifier & identifier, int button, bool value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::Button, button))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
    if (!m_configuring || !m_mappingCallback.on_data)
    {
        return;
    }

    PreSetButton(identifier, button);
    if (value == GetButton(identifier, button))
    {
        return;
    }
    m_mappingCallback.on_data(MappingData{
        .engine = GetEngineName(),
        .pad = identifier,
        .type = EngineInputType::Button,
        .index = button,
        .button_value = value,
    });
}

void InputEngine::TriggerOnHatButtonChange(const PadIdentifier & identifier, int button, uint8_t value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::HatButton, button))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
    if (!m_configuring || !m_mappingCallback.on_data)
    {
        return;
    }
    for (std::size_t index = 1; index < 0xff; index <<= 1)
    {
        bool button_value = (value & index) != 0;
        if (button_value == GetHatButton(identifier, button, static_cast<uint8_t>(index)))
        {
            continue;
        }
        m_mappingCallback.on_data(MappingData{
            .engine = GetEngineName(),
            .pad = identifier,
            .type = EngineInputType::HatButton,
            .index = button,
            .hat_name = GetHatButtonName(static_cast<uint8_t>(index)),
        });
    }
}

void InputEngine::TriggerOnAxisChange(const PadIdentifier & identifier, int axis, float value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::Analog, axis))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
    if (!m_configuring || !m_mappingCallback.on_data)
    {
        return;
    }
    if (std::abs(value - GetAxis(identifier, axis)) < 0.5f)
    {
        return;
    }
    m_mappingCallback.on_data(MappingData{
        .engine = GetEngineName(),
        .pad = identifier,
        .type = EngineInputType::Analog,
        .index = axis,
        .axis_value = value,
    });
}

void InputEngine::TriggerOnBatteryChange(const PadIdentifier & identifier, [[maybe_unused]] BatteryLevel value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::Battery, 0))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
}

void InputEngine::TriggerOnColorChange(const PadIdentifier & identifier, [[maybe_unused]] InputBodyColor value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::Color, 0))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
}

void InputEngine::TriggerOnMotionChange(const PadIdentifier & identifier, int motion, const BasicMotion & value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::Motion, motion))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
    if (!m_configuring || !m_mappingCallback.on_data)
    {
        return;
    }
    const BasicMotion old_value = GetMotion(identifier, motion);
    bool is_active = false;
    if (std::abs(value.accel_x - old_value.accel_x) > 1.5f ||
        std::abs(value.accel_y - old_value.accel_y) > 1.5f ||
        std::abs(value.accel_z - old_value.accel_z) > 1.5f)
    {
        is_active = true;
    }
    if (std::abs(value.gyro_x - old_value.gyro_x) > 0.6f ||
        std::abs(value.gyro_y - old_value.gyro_y) > 0.6f ||
        std::abs(value.gyro_z - old_value.gyro_z) > 0.6f)
    {
        is_active = true;
    }
    if (!is_active)
    {
        return;
    }
    m_mappingCallback.on_data(MappingData{
        .engine = GetEngineName(),
        .pad = identifier,
        .type = EngineInputType::Motion,
        .index = motion,
        .motion_value = value,
    });
}

void InputEngine::TriggerOnCameraChange(const PadIdentifier & identifier, [[maybe_unused]] const CameraStatus & value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::Camera, 0))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
}

void InputEngine::TriggerOnNfcChange(const PadIdentifier & identifier, [[maybe_unused]] const InputNfcStatus & value)
{
    std::scoped_lock lock{m_mutexCallback};
    for (const std::pair<const int, InputIdentifier> & poller_pair : m_callbackList)
    {
        const InputIdentifier & poller = poller_pair.second;
        if (!IsInputIdentifierEqual(poller, identifier, EngineInputType::Nfc, 0))
        {
            continue;
        }
        if (poller.callback.on_change)
        {
            poller.callback.on_change();
        }
    }
}

bool InputEngine::IsInputIdentifierEqual(const InputIdentifier & input_identifier, const PadIdentifier & identifier, EngineInputType type, int index) const
{
    if (input_identifier.type != type)
    {
        return false;
    }
    if (input_identifier.index != index)
    {
        return false;
    }
    if (input_identifier.identifier != identifier)
    {
        return false;
    }
    return true;
}

void InputEngine::BeginConfiguration()
{
    m_configuring = true;
}

void InputEngine::EndConfiguration()
{
    m_configuring = false;
}

const std::string & InputEngine::GetEngineName() const
{
    return m_inputEngine;
}

int InputEngine::SetCallback(InputIdentifier input_identifier)
{
    std::scoped_lock lock{m_mutexCallback};
    m_callbackList.insert_or_assign(m_lastCallbackKey, std::move(input_identifier));
    return m_lastCallbackKey++;
}

void InputEngine::SetMappingCallback(MappingCallback callback)
{
    std::scoped_lock lock{m_mutexCallback};
    m_mappingCallback = std::move(callback);
}

void InputEngine::DeleteCallback(int key)
{
    std::scoped_lock lock{m_mutexCallback};
    const CallbackMap::iterator iterator = m_callbackList.find(key);
    if (iterator == m_callbackList.end())
    {
        LOG_ERROR(Input, "Tried to delete non-existent callback {}", key);
        return;
    }
    m_callbackList.erase(iterator);
}
