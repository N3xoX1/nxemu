// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "device_interface.h"
#include "yuzu_common/common_types.h"

#include "input_engine.h"
#include "input_poller.h"

class DummyInput final : public InputDevice
{
public:
    explicit DummyInput() = default;
};

class InputFromButton final : public InputDevice
{
public:
    explicit InputFromButton(PadIdentifier identifier_, int button_, bool turbo_, bool toggle_, bool inverted_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_button(button_),
        m_turbo(turbo_),
        m_toggle(toggle_),
        m_inverted(inverted_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Button,
            .index = m_button,
            .callback = engine_callback,
        };
        m_lastButtonValue = false;
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromButton() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    ButtonStatus GetStatus() const
    {
        return {
            .value = m_inputEngine->GetButton(m_identifier, m_button),
            .inverted = m_inverted,
            .toggle = m_toggle,
            .turbo = m_turbo,
        };
    }

    void ForceUpdate() override
    {
        const CallbackStatus status{
            .type = InputType::Button,
            .button_status = GetStatus(),
        };

        m_lastButtonValue = status.button_status.value;
        TriggerOnChange(status);
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Button,
            .button_status = GetStatus(),
        };

        if (status.button_status.value != m_lastButtonValue)
        {
            m_lastButtonValue = status.button_status.value;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    const int m_button;
    const bool m_turbo;
    const bool m_toggle;
    const bool m_inverted;
    int m_callbackKey;
    bool m_lastButtonValue;
    InputEngine * m_inputEngine;
};

class InputFromHatButton final : public InputDevice
{
public:
    explicit InputFromHatButton(PadIdentifier identifier_, int button_, u8 direction_, bool turbo_, bool toggle_, bool inverted_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_button(button_),
        m_direction(direction_),
        m_turbo(turbo_),
        m_toggle(toggle_),
        m_inverted(inverted_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::HatButton,
            .index = m_button,
            .callback = engine_callback,
        };
        m_lastButtonValue = false;
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromHatButton() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    ButtonStatus GetStatus() const
    {
        return {
            .value = m_inputEngine->GetHatButton(m_identifier, m_button, m_direction),
            .inverted = m_inverted,
            .toggle = m_toggle,
            .turbo = m_turbo,
        };
    }

    void ForceUpdate() override
    {
        const CallbackStatus status{
            .type = InputType::Button,
            .button_status = GetStatus(),
        };

        m_lastButtonValue = status.button_status.value;
        TriggerOnChange(status);
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Button,
            .button_status = GetStatus(),
        };

        if (status.button_status.value != m_lastButtonValue)
        {
            m_lastButtonValue = status.button_status.value;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    const int m_button;
    const u8 m_direction;
    const bool m_turbo;
    const bool m_toggle;
    const bool m_inverted;
    int m_callbackKey;
    bool m_lastButtonValue;
    InputEngine * m_inputEngine;
};

class InputFromStick final : public InputDevice
{
public:
    explicit InputFromStick(PadIdentifier identifier_, int axis_x_, int axis_y_, AnalogProperties properties_x_, AnalogProperties properties_y_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_axisX(axis_x_),
        m_axisY(axis_y_),
        m_propertiesX(properties_x_),
        m_propertiesY(properties_y_),
        m_inputEngine(input_engine_),
        m_invertAxisY{input_engine_->GetEngineName() == "sdl"}
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier x_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axisX,
            .callback = engine_callback,
        };
        const InputIdentifier y_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axisY,
            .callback = engine_callback,
        };
        m_lastAxisXValue = 0.0f;
        m_lastAxisYValue = 0.0f;
        m_callbackKeyX = m_inputEngine->SetCallback(x_input_identifier);
        m_callbackKeyY = m_inputEngine->SetCallback(y_input_identifier);
    }

    ~InputFromStick() override
    {
        m_inputEngine->DeleteCallback(m_callbackKeyX);
        m_inputEngine->DeleteCallback(m_callbackKeyY);
    }

    StickStatus GetStatus() const
    {
        StickStatus status;
        status.x = {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axisX),
            .properties = m_propertiesX,
        };
        status.y = {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axisY),
            .properties = m_propertiesY,
        };
        // This is a workaround to keep compatibility with old yuzu versions. Vertical axis is
        // inverted on SDL compared to Nintendo
        if (m_invertAxisY)
        {
            status.y.raw_value = -status.y.raw_value;
        }
        return status;
    }

    void ForceUpdate() override
    {
        const CallbackStatus status{
            .type = InputType::Stick,
            .stick_status = GetStatus(),
        };

        m_lastAxisXValue = status.stick_status.x.raw_value;
        m_lastAxisYValue = status.stick_status.y.raw_value;
        TriggerOnChange(status);
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Stick,
            .stick_status = GetStatus(),
        };

        if (status.stick_status.x.raw_value != m_lastAxisXValue ||
            status.stick_status.y.raw_value != m_lastAxisYValue)
        {
            m_lastAxisXValue = status.stick_status.x.raw_value;
            m_lastAxisYValue = status.stick_status.y.raw_value;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    const int m_axisX;
    const int m_axisY;
    const AnalogProperties m_propertiesX;
    const AnalogProperties m_propertiesY;
    int m_callbackKeyX;
    int m_callbackKeyY;
    float m_lastAxisXValue;
    float m_lastAxisYValue;
    InputEngine * m_inputEngine;
    const bool m_invertAxisY;
};

class InputFromTouch final : public InputDevice
{
public:
    explicit InputFromTouch(PadIdentifier identifier_, int button_, bool toggle_, bool inverted_, int axis_x_, int axis_y_, AnalogProperties properties_x_, AnalogProperties properties_y_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_button(button_),
        m_toggle(toggle_),
        m_inverted(inverted_),
        m_axisX(axis_x_),
        m_axisY(axis_y_),
        m_propertiesX(properties_x_),
        m_propertiesY(properties_y_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier button_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Button,
            .index = m_button,
            .callback = engine_callback,
        };
        const InputIdentifier x_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axisX,
            .callback = engine_callback,
        };
        const InputIdentifier y_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axisY,
            .callback = engine_callback,
        };
        m_lastAxisXValue = 0.0f;
        m_lastAxisYValue = 0.0f;
        m_lastButtonValue = false;
        m_callbackKeyButton = m_inputEngine->SetCallback(button_input_identifier);
        m_callbackKeyX = m_inputEngine->SetCallback(x_input_identifier);
        m_callbackKeyY = m_inputEngine->SetCallback(y_input_identifier);
    }

    ~InputFromTouch() override
    {
        m_inputEngine->DeleteCallback(m_callbackKeyButton);
        m_inputEngine->DeleteCallback(m_callbackKeyX);
        m_inputEngine->DeleteCallback(m_callbackKeyY);
    }

    TouchStatus GetStatus() const
    {
        TouchStatus status{};
        status.pressed = {
            .value = m_inputEngine->GetButton(m_identifier, m_button),
            .inverted = m_inverted,
            .toggle = m_toggle,
        };
        status.x = {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axisX),
            .properties = m_propertiesX,
        };
        status.y = {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axisY),
            .properties = m_propertiesY,
        };
        return status;
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Touch,
            .touch_status = GetStatus(),
        };

        if (status.touch_status.x.raw_value != m_lastAxisXValue ||
            status.touch_status.y.raw_value != m_lastAxisYValue ||
            status.touch_status.pressed.value != m_lastButtonValue)
        {
            m_lastAxisXValue = status.touch_status.x.raw_value;
            m_lastAxisYValue = status.touch_status.y.raw_value;
            m_lastButtonValue = status.touch_status.pressed.value;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    const int m_button;
    const bool m_toggle;
    const bool m_inverted;
    const int m_axisX;
    const int m_axisY;
    const AnalogProperties m_propertiesX;
    const AnalogProperties m_propertiesY;
    int m_callbackKeyButton;
    int m_callbackKeyX;
    int m_callbackKeyY;
    bool m_lastButtonValue;
    float m_lastAxisXValue;
    float m_lastAxisYValue;
    InputEngine * m_inputEngine;
};

class InputFromTrigger final : public InputDevice
{
public:
    explicit InputFromTrigger(PadIdentifier identifier_, int button_, bool toggle_, bool inverted_, int axis_, AnalogProperties properties_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_button(button_),
        m_toggle(toggle_),
        m_inverted(inverted_),
        m_axis(axis_),
        m_properties(properties_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier button_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Button,
            .index = m_button,
            .callback = engine_callback,
        };
        const InputIdentifier axis_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axis,
            .callback = engine_callback,
        };
        m_lastAxisValue = 0.0f;
        m_lastButtonValue = false;
        m_callbackKeyButton = m_inputEngine->SetCallback(button_input_identifier);
        m_axisCallbackKey = m_inputEngine->SetCallback(axis_input_identifier);
    }

    ~InputFromTrigger() override
    {
        m_inputEngine->DeleteCallback(m_callbackKeyButton);
        m_inputEngine->DeleteCallback(m_axisCallbackKey);
    }

    TriggerStatus GetStatus() const
    {
        const AnalogStatus analog_status{
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axis),
            .properties = m_properties,
        };
        const ButtonStatus button_status{
            .value = m_inputEngine->GetButton(m_identifier, m_button),
            .inverted = m_inverted,
            .toggle = m_toggle,
        };
        return {
            .analog = analog_status,
            .pressed = button_status,
        };
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Trigger,
            .trigger_status = GetStatus(),
        };

        if (status.trigger_status.analog.raw_value != m_lastAxisValue ||
            status.trigger_status.pressed.value != m_lastButtonValue)
        {
            m_lastAxisValue = status.trigger_status.analog.raw_value;
            m_lastButtonValue = status.trigger_status.pressed.value;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    const int m_button;
    const bool m_toggle;
    const bool m_inverted;
    const int m_axis;
    const AnalogProperties m_properties;
    int m_callbackKeyButton;
    int m_axisCallbackKey;
    bool m_lastButtonValue;
    float m_lastAxisValue;
    InputEngine * m_inputEngine;
};

class InputFromAnalog final : public InputDevice
{
public:
    explicit InputFromAnalog(PadIdentifier identifier_, int axis_, AnalogProperties properties_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_axis(axis_),
        m_properties(properties_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axis,
            .callback = engine_callback,
        };
        m_lastAxisValue = 0.0f;
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromAnalog() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    AnalogStatus GetStatus() const
    {
        return {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axis),
            .properties = m_properties,
        };
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Analog,
            .analog_status = GetStatus(),
        };

        if (status.analog_status.raw_value != m_lastAxisValue)
        {
            m_lastAxisValue = status.analog_status.raw_value;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    const int m_axis;
    const AnalogProperties m_properties;
    int m_callbackKey;
    float m_lastAxisValue;
    InputEngine * m_inputEngine;
};

class InputFromBattery final : public InputDevice
{
public:
    explicit InputFromBattery(PadIdentifier identifier_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Battery,
            .index = 0,
            .callback = engine_callback,
        };
        m_lastBatteryValue = BatteryStatus::Charging;
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromBattery() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    BatteryStatus GetStatus() const
    {
        return m_inputEngine->GetBattery(m_identifier);
    }

    void ForceUpdate() override
    {
        const CallbackStatus status{
            .type = InputType::Battery,
            .battery_status = GetStatus(),
        };

        m_lastBatteryValue = status.battery_status;
        TriggerOnChange(status);
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Battery,
            .battery_status = GetStatus(),
        };

        if (status.battery_status != m_lastBatteryValue)
        {
            m_lastBatteryValue = status.battery_status;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    int m_callbackKey;
    BatteryStatus m_lastBatteryValue;
    InputEngine * m_inputEngine;
};

class InputFromColor final : public InputDevice
{
public:
    explicit InputFromColor(PadIdentifier identifier_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Color,
            .index = 0,
            .callback = engine_callback,
        };
        m_lastColorValue = {};
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromColor() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    InputBodyColor GetStatus() const
    {
        return m_inputEngine->GetColor(m_identifier);
    }

    void ForceUpdate() override
    {
        const CallbackStatus status{
            .type = InputType::Color,
            .color_status = GetStatus(),
        };

        m_lastColorValue = status.color_status;
        TriggerOnChange(status);
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Color,
            .color_status = GetStatus(),
        };

        if (status.color_status.body != m_lastColorValue.body)
        {
            m_lastColorValue = status.color_status;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    int m_callbackKey;
    InputBodyColor m_lastColorValue;
    InputEngine * m_inputEngine;
};

class InputFromMotion final : public InputDevice
{
public:
    explicit InputFromMotion(PadIdentifier identifier_, int motion_sensor_, float gyro_threshold_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_motionSensor(motion_sensor_),
        m_gyroThreshold(gyro_threshold_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Motion,
            .index = m_motionSensor,
            .callback = engine_callback,
        };
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromMotion() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    MotionStatus GetStatus() const
    {
        const BasicMotion basic_motion = m_inputEngine->GetMotion(m_identifier, m_motionSensor);
        MotionStatus status{};
        const AnalogProperties properties = {
            .deadzone = 0.0f,
            .range = 1.0f,
            .threshold = m_gyroThreshold,
            .offset = 0.0f,
        };
        status.accel.x = {.raw_value = basic_motion.accel_x, .properties = properties};
        status.accel.y = {.raw_value = basic_motion.accel_y, .properties = properties};
        status.accel.z = {.raw_value = basic_motion.accel_z, .properties = properties};
        status.gyro.x = {.raw_value = basic_motion.gyro_x, .properties = properties};
        status.gyro.y = {.raw_value = basic_motion.gyro_y, .properties = properties};
        status.gyro.z = {.raw_value = basic_motion.gyro_z, .properties = properties};
        status.delta_timestamp = basic_motion.delta_timestamp;
        return status;
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Motion,
            .motion_status = GetStatus(),
        };

        TriggerOnChange(status);
    }

private:
    const PadIdentifier m_identifier;
    const int m_motionSensor;
    const float m_gyroThreshold;
    int m_callbackKey;
    InputEngine * m_inputEngine;
};

class InputFromAxisMotion final : public InputDevice
{
public:
    explicit InputFromAxisMotion(PadIdentifier identifier_, int axis_x_, int axis_y_, int axis_z_, AnalogProperties properties_x_, AnalogProperties properties_y_, AnalogProperties properties_z_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_axisX(axis_x_),
        m_axisY(axis_y_),
        m_axisZ(axis_z_),
        m_propertiesX(properties_x_),
        m_propertiesY(properties_y_),
        m_propertiesZ(properties_z_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier x_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axisX,
            .callback = engine_callback,
        };
        const InputIdentifier y_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axisY,
            .callback = engine_callback,
        };
        const InputIdentifier z_input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Analog,
            .index = m_axisZ,
            .callback = engine_callback,
        };
        m_lastAxisXValue = 0.0f;
        m_lastAxisYValue = 0.0f;
        m_lastAxisZValue = 0.0f;
        m_callbackKeyX = m_inputEngine->SetCallback(x_input_identifier);
        m_callbackKeyY = m_inputEngine->SetCallback(y_input_identifier);
        m_callbackKeyZ = m_inputEngine->SetCallback(z_input_identifier);
    }

    ~InputFromAxisMotion() override
    {
        m_inputEngine->DeleteCallback(m_callbackKeyX);
        m_inputEngine->DeleteCallback(m_callbackKeyY);
        m_inputEngine->DeleteCallback(m_callbackKeyZ);
    }

    MotionStatus GetStatus() const
    {
        MotionStatus status{};
        status.gyro.x = {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axisX),
            .properties = m_propertiesX,
        };
        status.gyro.y = {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axisY),
            .properties = m_propertiesY,
        };
        status.gyro.z = {
            .raw_value = m_inputEngine->GetAxis(m_identifier, m_axisZ),
            .properties = m_propertiesZ,
        };
        status.delta_timestamp = 1000;
        status.force_update = true;
        return status;
    }

    void ForceUpdate() override
    {
        const CallbackStatus status{
            .type = InputType::Motion,
            .motion_status = GetStatus(),
        };

        m_lastAxisXValue = status.motion_status.gyro.x.raw_value;
        m_lastAxisYValue = status.motion_status.gyro.y.raw_value;
        m_lastAxisZValue = status.motion_status.gyro.z.raw_value;
        TriggerOnChange(status);
    }

    void OnChange()
    {
        const CallbackStatus status{
            .type = InputType::Motion,
            .motion_status = GetStatus(),
        };

        if (status.motion_status.gyro.x.raw_value != m_lastAxisXValue ||
            status.motion_status.gyro.y.raw_value != m_lastAxisYValue ||
            status.motion_status.gyro.z.raw_value != m_lastAxisZValue)
        {
            m_lastAxisXValue = status.motion_status.gyro.x.raw_value;
            m_lastAxisYValue = status.motion_status.gyro.y.raw_value;
            m_lastAxisZValue = status.motion_status.gyro.z.raw_value;
            TriggerOnChange(status);
        }
    }

private:
    const PadIdentifier m_identifier;
    const int m_axisX;
    const int m_axisY;
    const int m_axisZ;
    const AnalogProperties m_propertiesX;
    const AnalogProperties m_propertiesY;
    const AnalogProperties m_propertiesZ;
    int m_callbackKeyX;
    int m_callbackKeyY;
    int m_callbackKeyZ;
    float m_lastAxisXValue;
    float m_lastAxisYValue;
    float m_lastAxisZValue;
    InputEngine * m_inputEngine;
};

class InputFromCamera final : public InputDevice
{
public:
    explicit InputFromCamera(PadIdentifier identifier_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Camera,
            .index = 0,
            .callback = engine_callback,
        };
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromCamera() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    CameraStatus GetStatus() const
    {
        return m_inputEngine->GetCamera(m_identifier);
    }

    void ForceUpdate() override
    {
        OnChange();
    }

    void OnChange()
    {
        const CameraStatus camera_status = GetStatus();

        const CallbackStatus status{
            .type = InputType::IrSensor,
            .camera_status = camera_status.format,
            .raw_data = camera_status.data,
        };

        TriggerOnChange(status);
    }

private:
    const PadIdentifier m_identifier;
    int m_callbackKey;
    InputEngine * m_inputEngine;
};

class InputFromNfc final : public InputDevice
{
public:
    explicit InputFromNfc(PadIdentifier identifier_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_inputEngine(input_engine_)
    {
        UpdateCallback engine_callback{[this]() { OnChange(); }};
        const InputIdentifier input_identifier{
            .identifier = m_identifier,
            .type = EngineInputType::Nfc,
            .index = 0,
            .callback = engine_callback,
        };
        m_callbackKey = m_inputEngine->SetCallback(input_identifier);
    }

    ~InputFromNfc() override
    {
        m_inputEngine->DeleteCallback(m_callbackKey);
    }

    InputNfcStatus GetStatus() const
    {
        return m_inputEngine->GetNfc(m_identifier);
    }

    void ForceUpdate() override
    {
        OnChange();
    }

    void OnChange()
    {
        const InputNfcStatus nfc_status = GetStatus();

        const CallbackStatus status{
            .type = InputType::Nfc,
            .nfc_status = nfc_status,
        };

        TriggerOnChange(status);
    }

private:
    const PadIdentifier m_identifier;
    int m_callbackKey;
    InputEngine * m_inputEngine;
};

class OutputFromIdentifier final : public OutputDevice
{
public:
    explicit OutputFromIdentifier(PadIdentifier identifier_, InputEngine * input_engine_) :
        m_identifier(identifier_),
        m_inputEngine(input_engine_)
    {
    }

    InputDriverResult SetLED(const LedStatus & led_status) override
    {
        return m_inputEngine->SetLeds(m_identifier, led_status);
    }

    InputDriverResult SetVibration(const VibrationStatus & vibration_status) override
    {
        return m_inputEngine->SetVibration(m_identifier, vibration_status);
    }

    bool IsVibrationEnabled() override
    {
        return m_inputEngine->IsVibrationEnabled(m_identifier);
    }

    InputDriverResult SetPollingMode(InputPollingMode polling_mode) override
    {
        return m_inputEngine->SetPollingMode(m_identifier, polling_mode);
    }

    InputDriverResult SetCameraFormat(InputCameraFormat camera_format) override
    {
        return m_inputEngine->SetCameraFormat(m_identifier, camera_format);
    }

    InputNfcState SupportsNfc() const override
    {
        return m_inputEngine->SupportsNfc(m_identifier);
    }

    InputNfcState StartNfcPolling() override
    {
        return m_inputEngine->StartNfcPolling(m_identifier);
    }

    InputNfcState StopNfcPolling() override
    {
        return m_inputEngine->StopNfcPolling(m_identifier);
    }

    InputNfcState ReadAmiiboData(std::vector<u8> & out_data) override
    {
        return m_inputEngine->ReadAmiiboData(m_identifier, out_data);
    }

    InputNfcState WriteNfcData(const std::vector<u8> & data) override
    {
        return m_inputEngine->WriteNfcData(m_identifier, data);
    }

    InputNfcState ReadMifareData(const InputMifareRequest & request, InputMifareRequest & out_data) override
    {
        return m_inputEngine->ReadMifareData(m_identifier, request, out_data);
    }

    InputNfcState WriteMifareData(const InputMifareRequest & request) override
    {
        return m_inputEngine->WriteMifareData(m_identifier, request);
    }

private:
    const PadIdentifier m_identifier;
    InputEngine * m_inputEngine;
};

std::unique_ptr<InputDevice> InputFactory::CreateButtonDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    const int button_id = params.Get("button", 0);
    const int keyboard_key = params.Get("code", 0);
    const bool toggle = params.Get("toggle", false) != 0;
    const bool inverted = params.Get("inverted", false) != 0;
    const bool turbo = params.Get("turbo", false) != 0;
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetButton(identifier, button_id);
    m_inputEngine->PreSetButton(identifier, keyboard_key);
    if (keyboard_key != 0)
    {
        return std::make_unique<InputFromButton>(identifier, keyboard_key, turbo, toggle, inverted, m_inputEngine.get());
    }
    return std::make_unique<InputFromButton>(identifier, button_id, turbo, toggle, inverted, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateHatButtonDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    const int button_id = params.Get("hat", 0);
    const u8 direction = m_inputEngine->GetHatButtonId(params.Get("direction", ""));
    const bool toggle = params.Get("toggle", false) != 0;
    const bool inverted = params.Get("inverted", false) != 0;
    const bool turbo = params.Get("turbo", false) != 0;

    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetHatButton(identifier, button_id);
    return std::make_unique<InputFromHatButton>(identifier, button_id, direction, turbo, toggle, inverted, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateStickDevice(const Common::ParamPackage & params)
{
    const float deadzone = std::clamp(params.Get("deadzone", 0.15f), 0.0f, 1.0f);
    const float range = std::clamp(params.Get("range", 0.95f), 0.25f, 1.50f);
    const float threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f);
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    const int axis_x = params.Get("axis_x", 0);
    const AnalogProperties properties_x = {
        .deadzone = deadzone,
        .range = range,
        .threshold = threshold,
        .offset = std::clamp(params.Get("offset_x", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert_x", "+") == "-",
    };

    const int axis_y = params.Get("axis_y", 1);
    const AnalogProperties properties_y = {
        .deadzone = deadzone,
        .range = range,
        .threshold = threshold,
        .offset = std::clamp(params.Get("offset_y", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert_y", "+") != "+",
    };
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetAxis(identifier, axis_x);
    m_inputEngine->PreSetAxis(identifier, axis_y);
    return std::make_unique<InputFromStick>(identifier, axis_x, axis_y, properties_x, properties_y, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateAnalogDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    const int axis = params.Get("axis", 0);
    const AnalogProperties properties = {
        .deadzone = std::clamp(params.Get("deadzone", 0.0f), 0.0f, 1.0f),
        .range = std::clamp(params.Get("range", 1.0f), 0.25f, 1.50f),
        .threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f),
        .offset = std::clamp(params.Get("offset", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert", "+") == "-",
        .inverted_button = params.Get("inverted", false) != 0,
        .toggle = params.Get("toggle", false) != 0,
    };
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetAxis(identifier, axis);
    return std::make_unique<InputFromAnalog>(identifier, axis, properties, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateTriggerDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    const int button = params.Get("button", 0);
    const bool toggle = params.Get("toggle", false) != 0;
    const bool inverted = params.Get("inverted", false) != 0;

    const int axis = params.Get("axis", 0);
    const AnalogProperties properties = {
        .deadzone = std::clamp(params.Get("deadzone", 0.0f), 0.0f, 1.0f),
        .range = std::clamp(params.Get("range", 1.0f), 0.25f, 2.50f),
        .threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f),
        .offset = std::clamp(params.Get("offset", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert", false) != 0,
    };
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetAxis(identifier, axis);
    m_inputEngine->PreSetButton(identifier, button);
    return std::make_unique<InputFromTrigger>(identifier, button, toggle, inverted, axis, properties, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateTouchDevice(const Common::ParamPackage & params)
{
    const float deadzone = std::clamp(params.Get("deadzone", 0.0f), 0.0f, 1.0f);
    const float range = std::clamp(params.Get("range", 1.0f), 0.25f, 1.50f);
    const float threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f);
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    const int button = params.Get("button", 0);
    const bool toggle = params.Get("toggle", false) != 0;
    const bool inverted = params.Get("inverted", false) != 0;

    const int axis_x = params.Get("axis_x", 0);
    const AnalogProperties properties_x = {
        .deadzone = deadzone,
        .range = range,
        .threshold = threshold,
        .offset = std::clamp(params.Get("offset_x", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert_x", "+") == "-",
    };

    const int axis_y = params.Get("axis_y", 1);
    const AnalogProperties properties_y = {
        .deadzone = deadzone,
        .range = range,
        .threshold = threshold,
        .offset = std::clamp(params.Get("offset_y", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert_y", false) != 0,
    };
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetAxis(identifier, axis_x);
    m_inputEngine->PreSetAxis(identifier, axis_y);
    m_inputEngine->PreSetButton(identifier, button);
    return std::make_unique<InputFromTouch>(identifier, button, toggle, inverted, axis_x, axis_y, properties_x, properties_y, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateBatteryDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    m_inputEngine->PreSetController(identifier);
    return std::make_unique<InputFromBattery>(identifier, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateColorDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    m_inputEngine->PreSetController(identifier);
    return std::make_unique<InputFromColor>(identifier, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateMotionDevice(Common::ParamPackage params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    if (params.Has("motion"))
    {
        const int motion_sensor = params.Get("motion", 0);
        const float gyro_threshold = params.Get("threshold", 0.007f);
        m_inputEngine->PreSetController(identifier);
        m_inputEngine->PreSetMotion(identifier, motion_sensor);
        return std::make_unique<InputFromMotion>(identifier, motion_sensor, gyro_threshold, m_inputEngine.get());
    }

    const float deadzone = std::clamp(params.Get("deadzone", 0.15f), 0.0f, 1.0f);
    const float range = std::clamp(params.Get("range", 1.0f), 0.25f, 1.50f);
    const float threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f);

    const int axis_x = params.Get("axis_x", 0);
    const AnalogProperties properties_x = {
        .deadzone = deadzone,
        .range = range,
        .threshold = threshold,
        .offset = std::clamp(params.Get("offset_x", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert_x", "+") == "-",
    };

    const int axis_y = params.Get("axis_y", 1);
    const AnalogProperties properties_y = {
        .deadzone = deadzone,
        .range = range,
        .threshold = threshold,
        .offset = std::clamp(params.Get("offset_y", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert_y", "+") != "+",
    };

    const int axis_z = params.Get("axis_z", 1);
    const AnalogProperties properties_z = {
        .deadzone = deadzone,
        .range = range,
        .threshold = threshold,
        .offset = std::clamp(params.Get("offset_z", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert_z", "+") != "+",
    };
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetAxis(identifier, axis_x);
    m_inputEngine->PreSetAxis(identifier, axis_y);
    m_inputEngine->PreSetAxis(identifier, axis_z);
    return std::make_unique<InputFromAxisMotion>(identifier, axis_x, axis_y, axis_z, properties_x, properties_y, properties_z, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateCameraDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    m_inputEngine->PreSetController(identifier);
    return std::make_unique<InputFromCamera>(identifier, m_inputEngine.get());
}

std::unique_ptr<InputDevice> InputFactory::CreateNfcDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    m_inputEngine->PreSetController(identifier);
    return std::make_unique<InputFromNfc>(identifier, m_inputEngine.get());
}

InputFactory::InputFactory(std::shared_ptr<InputEngine> input_engine_) :
    m_inputEngine(std::move(input_engine_))
{
}

std::unique_ptr<InputDevice> InputFactory::Create(const Common::ParamPackage & params)
{
    if (params.Has("battery"))
    {
        return CreateBatteryDevice(params);
    }
    if (params.Has("color"))
    {
        return CreateColorDevice(params);
    }
    if (params.Has("camera"))
    {
        return CreateCameraDevice(params);
    }
    if (params.Has("nfc"))
    {
        return CreateNfcDevice(params);
    }
    if (params.Has("button") && params.Has("axis"))
    {
        return CreateTriggerDevice(params);
    }
    if (params.Has("button") && params.Has("axis_x") && params.Has("axis_y"))
    {
        return CreateTouchDevice(params);
    }
    if (params.Has("button") || params.Has("code"))
    {
        return CreateButtonDevice(params);
    }
    if (params.Has("hat"))
    {
        return CreateHatButtonDevice(params);
    }
    if (params.Has("axis_x") && params.Has("axis_y") && params.Has("axis_z"))
    {
        return CreateMotionDevice(params);
    }
    if (params.Has("motion"))
    {
        return CreateMotionDevice(params);
    }
    if (params.Has("axis_x") && params.Has("axis_y"))
    {
        return CreateStickDevice(params);
    }
    if (params.Has("axis"))
    {
        return CreateAnalogDevice(params);
    }
    LOG_ERROR(Input, "Invalid parameters given");
    return std::make_unique<DummyInput>();
}

OutputFactory::OutputFactory(std::shared_ptr<InputEngine> input_engine_) :
    m_inputEngine(std::move(input_engine_))
{
}

std::unique_ptr<OutputDevice> OutputFactory::Create(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };

    m_inputEngine->PreSetController(identifier);
    return std::make_unique<OutputFromIdentifier>(identifier, m_inputEngine.get());
}
