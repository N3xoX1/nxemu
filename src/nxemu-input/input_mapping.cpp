// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input_mapping.h"
#include "input_engine.h"
#include "input_settings.h"

MappingFactory::MappingFactory() = default;

void MappingFactory::BeginMapping(PollingInputType type)
{
    m_isEnabled = true;
    m_inputType = type;
    m_inputQueue.Clear();
    m_firstAxis = -1;
    m_secondAxis = -1;
}

Common::ParamPackage MappingFactory::GetNextInput()
{
    Common::ParamPackage input;
    m_inputQueue.Pop(input);
    return input;
}

void MappingFactory::RegisterInput(const MappingData & data)
{
    if (!m_isEnabled)
    {
        return;
    }
    if (!IsDriverValid(data))
    {
        return;
    }

    switch (m_inputType)
    {
    case PollingInputType::Button:
        RegisterButton(data);
        return;
    case PollingInputType::Stick:
        RegisterStick(data);
        return;
    case PollingInputType::Motion:
        RegisterMotion(data);
        return;
    default:
        return;
    }
}

void MappingFactory::StopMapping()
{
    m_isEnabled = false;
    m_inputType = PollingInputType::None;
    m_inputQueue.Clear();
}

void MappingFactory::RegisterButton(const MappingData & data)
{
    Common::ParamPackage new_input;
    new_input.Set("engine", data.engine);
    if (data.pad.guid.IsValid())
    {
        new_input.Set("guid", data.pad.guid.RawString());
    }
    new_input.Set("port", static_cast<int>(data.pad.port));
    new_input.Set("pad", static_cast<int>(data.pad.pad));

    switch (data.type)
    {
    case EngineInputType::Button:
        // Workaround for old compatibility
        if (data.engine == "keyboard")
        {
            new_input.Set("code", data.index);
            break;
        }
        new_input.Set("button", data.index);
        break;
    case EngineInputType::HatButton:
        new_input.Set("hat", data.index);
        new_input.Set("direction", data.hat_name);
        break;
    case EngineInputType::Analog:
        // Ignore mouse axis when mapping buttons
        if (data.engine == "mouse" && data.index != 4)
        {
            return;
        }
        new_input.Set("axis", data.index);
        new_input.Set("threshold", 0.5f);
        break;
    case EngineInputType::Motion:
        new_input.Set("motion", data.index);
        break;
    default:
        return;
    }
    m_inputQueue.Push(new_input);
}

void MappingFactory::RegisterStick(const MappingData & data)
{
    Common::ParamPackage new_input;
    new_input.Set("engine", data.engine);
    if (data.pad.guid.IsValid())
    {
        new_input.Set("guid", data.pad.guid.RawString());
    }
    new_input.Set("port", static_cast<int>(data.pad.port));
    new_input.Set("pad", static_cast<int>(data.pad.pad));

    // If engine is mouse map the mouse position as a joystick
    if (data.engine == "mouse")
    {
        new_input.Set("axis_x", 0);
        new_input.Set("axis_y", 1);
        new_input.Set("threshold", 0.5f);
        new_input.Set("range", 1.0f);
        new_input.Set("deadzone", 0.0f);
        m_inputQueue.Push(new_input);
        return;
    }

    switch (data.type)
    {
    case EngineInputType::Button:
    case EngineInputType::HatButton:
        RegisterButton(data);
        return;
    case EngineInputType::Analog:
        if (m_firstAxis == data.index)
        {
            return;
        }
        if (m_firstAxis == -1)
        {
            m_firstAxis = data.index;
            return;
        }
        new_input.Set("axis_x", m_firstAxis);
        new_input.Set("axis_y", data.index);
        new_input.Set("threshold", 0.5f);
        new_input.Set("range", 0.95f);
        new_input.Set("deadzone", 0.15f);
        break;
    default:
        return;
    }
    m_inputQueue.Push(new_input);
}

void MappingFactory::RegisterMotion(const MappingData & data)
{
    Common::ParamPackage new_input;
    new_input.Set("engine", data.engine);
    if (data.pad.guid.IsValid())
    {
        new_input.Set("guid", data.pad.guid.RawString());
    }
    new_input.Set("port", static_cast<int>(data.pad.port));
    new_input.Set("pad", static_cast<int>(data.pad.pad));

    // If engine is mouse map it automatically to mouse motion
    if (data.engine == "mouse")
    {
        new_input.Set("motion", 0);
        new_input.Set("pad", 1);
        new_input.Set("threshold", 0.001f);
        m_inputQueue.Push(new_input);
        return;
    }

    switch (data.type)
    {
    case EngineInputType::Button:
    case EngineInputType::HatButton:
        RegisterButton(data);
        return;
    case EngineInputType::Analog:
        if (m_firstAxis == data.index)
        {
            return;
        }
        if (m_secondAxis == data.index)
        {
            return;
        }
        if (m_firstAxis == -1)
        {
            m_firstAxis = data.index;
            return;
        }
        if (m_secondAxis == -1)
        {
            m_secondAxis = data.index;
            return;
        }
        new_input.Set("axis_x", m_firstAxis);
        new_input.Set("axis_y", m_secondAxis);
        new_input.Set("axis_z", data.index);
        new_input.Set("range", 1.0f);
        new_input.Set("deadzone", 0.20f);
        break;
    case EngineInputType::Motion:
        new_input.Set("motion", data.index);
        break;
    default:
        return;
    }
    m_inputQueue.Push(new_input);
}

bool MappingFactory::IsDriverValid(const MappingData & data) const
{
    // Only port 0 can be mapped on the keyboard
    if (data.engine == "keyboard" && data.pad.port != 0)
    {
        return false;
    }
    // Only port 0 can be mapped on the mouse
    if (data.engine == "mouse" && data.pad.port != 0)
    {
        return false;
    }
    // The following drivers don't need to be mapped
    if (data.engine == "analog_from_button")
    {
        return false;
    }
    if (data.engine == "virtual_gamepad")
    {
        return false;
    }
    return true;
}
