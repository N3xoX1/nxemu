// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <tuple>
#include <utility>
#include <vector>

#include "device_interface.h"
#include <cstdint>

#include "input_engine.h"
#include "input_poller.h"

namespace
{
class DummyInput final : public InputDevice
{
public:
    explicit DummyInput() = default;
};

struct EngineInput
{
    EngineInputType type;
    int index;
};

template <typename T>
bool StoreIfChanged(T & last, const T & value)
{
    if (last == value)
    {
        return false;
    }
    last = value;
    return true;
}

// A template rather than a virtual base, so the callbacks are removed before the reader they call is destroyed
template <typename Reader>
class EngineInputDevice final : public InputDevice
{
public:
    EngineInputDevice(InputEngine * engine, PadIdentifier identifier, Reader reader) :
        m_engine(engine),
        m_identifier(identifier),
        m_reader(std::move(reader))
    {
        for (const EngineInput & input : m_reader.Inputs())
        {
            m_callbackKeys.push_back(m_engine->SetCallback({
                .identifier = m_identifier,
                .type = input.type,
                .index = input.index,
                .callback = {[this]() { OnChange(); }},
            }));
        }
    }

    ~EngineInputDevice() override
    {
        for (int key : m_callbackKeys)
        {
            m_engine->DeleteCallback(key);
        }
    }

    void ForceUpdate() override
    {
        const CallbackStatus status = m_reader.Read(*m_engine, m_identifier);
        m_reader.Changed(status);
        TriggerOnChange(status);
    }

private:
    void OnChange()
    {
        const CallbackStatus status = m_reader.Read(*m_engine, m_identifier);
        if (m_reader.Changed(status))
        {
            TriggerOnChange(status);
        }
    }

    InputEngine * m_engine;
    const PadIdentifier m_identifier;
    Reader m_reader;
    std::vector<int> m_callbackKeys;
};

struct InputFromButton
{
    int button;
    bool last_value{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Button, button}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        return {
            .type = InputType::Button,
            .button_status = {.value = engine.GetButton(identifier, button)},
        };
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_value, status.button_status.value);
    }
};

struct InputFromHatButton
{
    int hat;
    uint8_t direction;
    bool last_value{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::HatButton, hat}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        return {
            .type = InputType::Button,
            .button_status = {.value = engine.GetHatButton(identifier, hat, direction)},
        };
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_value, status.button_status.value);
    }
};

struct InputFromStick
{
    int axis_x;
    int axis_y;
    AnalogProperties properties_x;
    AnalogProperties properties_y;
    bool invert_axis_y;
    std::pair<float, float> last_axes{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Analog, axis_x}, {EngineInputType::Analog, axis_y}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        CallbackStatus status{.type = InputType::Stick};
        status.stick_status.x = {.raw_value = engine.GetAxis(identifier, axis_x), .properties = properties_x};
        status.stick_status.y = {.raw_value = engine.GetAxis(identifier, axis_y), .properties = properties_y};
        if (invert_axis_y)
        {
            status.stick_status.y.raw_value = -status.stick_status.y.raw_value;
        }
        return status;
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_axes, {status.stick_status.x.raw_value, status.stick_status.y.raw_value});
    }
};

struct InputFromTouch
{
    int button;
    int axis_x;
    int axis_y;
    AnalogProperties properties_x;
    AnalogProperties properties_y;
    std::tuple<float, float, bool> last_touch{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Button, button}, {EngineInputType::Analog, axis_x}, {EngineInputType::Analog, axis_y}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        CallbackStatus status{.type = InputType::Touch};
        status.touch_status.pressed = {.value = engine.GetButton(identifier, button)};
        status.touch_status.x = {.raw_value = engine.GetAxis(identifier, axis_x), .properties = properties_x};
        status.touch_status.y = {.raw_value = engine.GetAxis(identifier, axis_y), .properties = properties_y};
        return status;
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_touch, {status.touch_status.x.raw_value, status.touch_status.y.raw_value, status.touch_status.pressed.value});
    }
};

struct InputFromTrigger
{
    int button;
    int axis;
    AnalogProperties properties;
    std::pair<float, bool> last_trigger{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Button, button}, {EngineInputType::Analog, axis}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        CallbackStatus status{.type = InputType::Trigger};
        status.trigger_status.analog = {.raw_value = engine.GetAxis(identifier, axis), .properties = properties};
        status.trigger_status.pressed = {.value = engine.GetButton(identifier, button)};
        return status;
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_trigger, {status.trigger_status.analog.raw_value, status.trigger_status.pressed.value});
    }
};

struct InputFromAnalog
{
    int axis;
    AnalogProperties properties;
    float last_value{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Analog, axis}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        return {
            .type = InputType::Analog,
            .analog_status = {.raw_value = engine.GetAxis(identifier, axis), .properties = properties},
        };
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_value, status.analog_status.raw_value);
    }
};

struct InputFromBattery
{
    BatteryStatus last_value{BatteryStatus::Charging};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Battery, 0}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        return {
            .type = InputType::Battery,
            .battery_status = engine.GetBattery(identifier),
        };
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_value, status.battery_status);
    }
};

struct InputFromColor
{
    uint32_t last_body{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Color, 0}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        return {
            .type = InputType::Color,
            .color_status = engine.GetColor(identifier),
        };
    }

    bool Changed(const CallbackStatus & status)
    {
        return StoreIfChanged(last_body, status.color_status.body);
    }
};

struct InputFromMotion
{
    int motion_sensor;
    float gyro_threshold;

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Motion, motion_sensor}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        const BasicMotion basic_motion = engine.GetMotion(identifier, motion_sensor);
        const AnalogProperties properties = {
            .deadzone = 0.0f,
            .range = 1.0f,
            .threshold = gyro_threshold,
            .offset = 0.0f,
        };
        CallbackStatus status{.type = InputType::Motion};
        MotionStatus & motion = status.motion_status;
        motion.accel.x = {.raw_value = basic_motion.accel_x, .properties = properties};
        motion.accel.y = {.raw_value = basic_motion.accel_y, .properties = properties};
        motion.accel.z = {.raw_value = basic_motion.accel_z, .properties = properties};
        motion.gyro.x = {.raw_value = basic_motion.gyro_x, .properties = properties};
        motion.gyro.y = {.raw_value = basic_motion.gyro_y, .properties = properties};
        motion.gyro.z = {.raw_value = basic_motion.gyro_z, .properties = properties};
        motion.delta_timestamp = basic_motion.delta_timestamp;
        return status;
    }

    // Each sample's delta_timestamp feeds the rotation integration, so a repeated sample still counts
    bool Changed(const CallbackStatus &)
    {
        return true;
    }
};

struct InputFromAxisMotion
{
    int axis_x;
    int axis_y;
    int axis_z;
    AnalogProperties properties_x;
    AnalogProperties properties_y;
    AnalogProperties properties_z;
    std::tuple<float, float, float> last_axes{};

    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Analog, axis_x}, {EngineInputType::Analog, axis_y}, {EngineInputType::Analog, axis_z}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        CallbackStatus status{.type = InputType::Motion};
        MotionStatus & motion = status.motion_status;
        motion.gyro.x = {.raw_value = engine.GetAxis(identifier, axis_x), .properties = properties_x};
        motion.gyro.y = {.raw_value = engine.GetAxis(identifier, axis_y), .properties = properties_y};
        motion.gyro.z = {.raw_value = engine.GetAxis(identifier, axis_z), .properties = properties_z};
        motion.delta_timestamp = 1000;
        motion.force_update = true;
        return status;
    }

    bool Changed(const CallbackStatus & status)
    {
        const MotionStatus & motion = status.motion_status;
        return StoreIfChanged(last_axes, {motion.gyro.x.raw_value, motion.gyro.y.raw_value, motion.gyro.z.raw_value});
    }
};

struct InputFromCamera
{
    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Camera, 0}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        CameraStatus camera = engine.GetCamera(identifier);
        return {
            .type = InputType::IrSensor,
            .camera_status = camera.format,
            .raw_data = std::move(camera.data),
        };
    }

    bool Changed(const CallbackStatus &)
    {
        return true;
    }
};

struct InputFromNfc
{
    std::vector<EngineInput> Inputs() const
    {
        return {{EngineInputType::Nfc, 0}};
    }

    CallbackStatus Read(const InputEngine & engine, const PadIdentifier & identifier) const
    {
        return {
            .type = InputType::Nfc,
            .nfc_status = engine.GetNfc(identifier),
        };
    }

    bool Changed(const CallbackStatus &)
    {
        return true;
    }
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

    InputNfcState ReadAmiiboData(std::vector<uint8_t> & out_data) override
    {
        return m_inputEngine->ReadAmiiboData(m_identifier, out_data);
    }

    InputNfcState WriteNfcData(const std::vector<uint8_t> & data) override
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

PadIdentifier ParsePadIdentifier(const Common::ParamPackage & params)
{
    return {
        .guid = Common::UUID{params.Get("guid", "")},
        .port = static_cast<std::size_t>(params.Get("port", 0)),
        .pad = static_cast<std::size_t>(params.Get("pad", 0)),
    };
}

template <typename Reader>
std::unique_ptr<InputDevice> MakeEngineInputDevice(InputEngine * engine, const PadIdentifier & identifier, Reader reader)
{
    return std::make_unique<EngineInputDevice<Reader>>(engine, identifier, std::move(reader));
}
} // namespace

std::unique_ptr<InputDevice> InputFactory::CreateButtonDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    const int button_id = params.Get("button", 0);
    const int keyboard_key = params.Get("code", 0);
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetButton(identifier, button_id);
    m_inputEngine->PreSetButton(identifier, keyboard_key);
    if (keyboard_key != 0)
    {
        return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromButton{.button = keyboard_key});
    }
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromButton{.button = button_id});
}

std::unique_ptr<InputDevice> InputFactory::CreateHatButtonDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    const int button_id = params.Get("hat", 0);
    const uint8_t direction = m_inputEngine->GetHatButtonId(params.Get("direction", ""));

    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetHatButton(identifier, button_id);
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromHatButton{.hat = button_id, .direction = direction});
}

std::unique_ptr<InputDevice> InputFactory::CreateStickDevice(const Common::ParamPackage & params)
{
    const float deadzone = std::clamp(params.Get("deadzone", 0.15f), 0.0f, 1.0f);
    const float range = std::clamp(params.Get("range", 0.95f), 0.25f, 1.50f);
    const float threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f);
    const PadIdentifier identifier = ParsePadIdentifier(params);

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
    // SDL's vertical axis points the opposite way to Nintendo's
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromStick{.axis_x = axis_x, .axis_y = axis_y, .properties_x = properties_x, .properties_y = properties_y, .invert_axis_y = m_inputEngine->GetEngineName() == "sdl"});
}

std::unique_ptr<InputDevice> InputFactory::CreateAnalogDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    const int axis = params.Get("axis", 0);
    const AnalogProperties properties = {
        .deadzone = std::clamp(params.Get("deadzone", 0.0f), 0.0f, 1.0f),
        .range = std::clamp(params.Get("range", 1.0f), 0.25f, 1.50f),
        .threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f),
        .offset = std::clamp(params.Get("offset", 0.0f), -1.0f, 1.0f),
        .inverted = params.Get("invert", "+") == "-",
    };
    m_inputEngine->PreSetController(identifier);
    m_inputEngine->PreSetAxis(identifier, axis);
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromAnalog{.axis = axis, .properties = properties});
}

std::unique_ptr<InputDevice> InputFactory::CreateTriggerDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    const int button = params.Get("button", 0);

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
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromTrigger{.button = button, .axis = axis, .properties = properties});
}

std::unique_ptr<InputDevice> InputFactory::CreateTouchDevice(const Common::ParamPackage & params)
{
    const float deadzone = std::clamp(params.Get("deadzone", 0.0f), 0.0f, 1.0f);
    const float range = std::clamp(params.Get("range", 1.0f), 0.25f, 1.50f);
    const float threshold = std::clamp(params.Get("threshold", 0.5f), 0.0f, 1.0f);
    const PadIdentifier identifier = ParsePadIdentifier(params);

    const int button = params.Get("button", 0);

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
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromTouch{.button = button, .axis_x = axis_x, .axis_y = axis_y, .properties_x = properties_x, .properties_y = properties_y});
}

std::unique_ptr<InputDevice> InputFactory::CreateBatteryDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    m_inputEngine->PreSetController(identifier);
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromBattery{});
}

std::unique_ptr<InputDevice> InputFactory::CreateColorDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    m_inputEngine->PreSetController(identifier);
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromColor{});
}

std::unique_ptr<InputDevice> InputFactory::CreateMotionDevice(Common::ParamPackage params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    if (params.Has("motion"))
    {
        const int motion_sensor = params.Get("motion", 0);
        const float gyro_threshold = params.Get("threshold", 0.007f);
        m_inputEngine->PreSetController(identifier);
        m_inputEngine->PreSetMotion(identifier, motion_sensor);
        return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromMotion{.motion_sensor = motion_sensor, .gyro_threshold = gyro_threshold});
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
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromAxisMotion{.axis_x = axis_x, .axis_y = axis_y, .axis_z = axis_z, .properties_x = properties_x, .properties_y = properties_y, .properties_z = properties_z});
}

std::unique_ptr<InputDevice> InputFactory::CreateCameraDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    m_inputEngine->PreSetController(identifier);
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromCamera{});
}

std::unique_ptr<InputDevice> InputFactory::CreateNfcDevice(const Common::ParamPackage & params)
{
    const PadIdentifier identifier = ParsePadIdentifier(params);

    m_inputEngine->PreSetController(identifier);
    return MakeEngineInputDevice(m_inputEngine.get(), identifier, InputFromNfc{});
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
    const PadIdentifier identifier = ParsePadIdentifier(params);

    m_inputEngine->PreSetController(identifier);
    return std::make_unique<OutputFromIdentifier>(identifier, m_inputEngine.get());
}
