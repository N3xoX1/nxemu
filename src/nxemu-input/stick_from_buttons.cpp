// SPDX-FileCopyrightText: 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "stick_from_buttons.h"
#include "input_settings.h"
#include "yuzu_common/math_util.h"
#include <chrono>
#include <cmath>

class Stick final : public InputDevice
{
public:
    // Some games such as EARTH DEFENSE FORCE: WORLD BROTHERS
    // do not play nicely with the theoretical maximum range.
    // Using a value one lower from the maximum emulates real stick behavior.
    static constexpr float MAX_RANGE = 32766.0f / 32767.0f;
    static constexpr float TAU = Common::PI * 2.0f;
    // Use wider angle to ease the transition.
    static constexpr float APERTURE = TAU * 0.15f;

    using Button = std::unique_ptr<InputDevice>;

    Stick(Button up_, Button down_, Button left_, Button right_, Button modifier_, Button updater_, float modifier_scale_, float modifier_angle_) :
        up(std::move(up_)),
        down(std::move(down_)),
        left(std::move(left_)),
        right(std::move(right_)),
        modifier(std::move(modifier_)),
        updater(std::move(updater_)),
        modifier_scale(modifier_scale_),
        modifier_angle(modifier_angle_)
    {
        up->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateUpButtonStatus(callback_);
            },
        });
        down->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateDownButtonStatus(callback_);
            },
        });
        left->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateLeftButtonStatus(callback_);
            },
        });
        right->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateRightButtonStatus(callback_);
            },
        });
        modifier->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateModButtonStatus(callback_);
            },
        });
        updater->SetCallback({
            .on_change = [this]([[maybe_unused]] const CallbackStatus & callback_) { SoftUpdate(); },
        });
        last_x_axis_value = 0.0f;
        last_y_axis_value = 0.0f;
    }

    bool IsAngleGreater(float old_angle, float new_angle) const
    {
        const float top_limit = new_angle + APERTURE;
        return (old_angle > new_angle && old_angle <= top_limit) || (old_angle + TAU > new_angle && old_angle + TAU <= top_limit);
    }

    bool IsAngleSmaller(float old_angle, float new_angle) const
    {
        const float bottom_limit = new_angle - APERTURE;
        return (old_angle >= bottom_limit && old_angle < new_angle) || (old_angle - TAU >= bottom_limit && old_angle - TAU < new_angle);
    }

    float GetAngle(std::chrono::time_point<std::chrono::steady_clock> now) const
    {
        float new_angle = angle;

        float time_difference = static_cast<float>(std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update).count());
        time_difference /= 1000.0f;
        if (time_difference > 0.5f)
        {
            time_difference = 0.5f;
        }

        if (IsAngleGreater(new_angle, goal_angle))
        {
            new_angle -= modifier_angle * time_difference;
            if (new_angle < 0)
            {
                new_angle += TAU;
            }
            if (!IsAngleGreater(new_angle, goal_angle))
            {
                return goal_angle;
            }
        }
        else if (IsAngleSmaller(new_angle, goal_angle))
        {
            new_angle += modifier_angle * time_difference;
            if (new_angle >= TAU)
            {
                new_angle -= TAU;
            }
            if (!IsAngleSmaller(new_angle, goal_angle))
            {
                return goal_angle;
            }
        }
        else
        {
            return goal_angle;
        }
        return new_angle;
    }

    void SetGoalAngle(bool r, bool l, bool u, bool d)
    {
        // Move to the right
        if (r && !u && !d)
        {
            goal_angle = 0.0f;
        }

        // Move to the upper right
        if (r && u && !d)
        {
            goal_angle = Common::PI * 0.25f;
        }

        // Move up
        if (u && !l && !r)
        {
            goal_angle = Common::PI * 0.5f;
        }

        // Move to the upper left
        if (l && u && !d)
        {
            goal_angle = Common::PI * 0.75f;
        }

        // Move to the left
        if (l && !u && !d)
        {
            goal_angle = Common::PI;
        }

        // Move to the bottom left
        if (l && !u && d)
        {
            goal_angle = Common::PI * 1.25f;
        }

        // Move down
        if (d && !l && !r)
        {
            goal_angle = Common::PI * 1.5f;
        }

        // Move to the bottom right
        if (r && !u && d)
        {
            goal_angle = Common::PI * 1.75f;
        }
    }

    void UpdateUpButtonStatus(const CallbackStatus & button_callback)
    {
        up_status = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateDownButtonStatus(const CallbackStatus & button_callback)
    {
        down_status = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateLeftButtonStatus(const CallbackStatus & button_callback)
    {
        left_status = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateRightButtonStatus(const CallbackStatus & button_callback)
    {
        right_status = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateModButtonStatus(const CallbackStatus & button_callback)
    {
        const ButtonStatus & new_status = button_callback.button_status;
        const bool new_button_value = new_status.inverted ? !new_status.value : new_status.value;
        modifier_status.toggle = new_status.toggle;

        // Update button status with current
        if (!modifier_status.toggle)
        {
            modifier_status.locked = false;
            if (modifier_status.value != new_button_value)
            {
                modifier_status.value = new_button_value;
            }
        }
        else
        {
            // Toggle button and lock status
            if (new_button_value && !modifier_status.locked)
            {
                modifier_status.locked = true;
                modifier_status.value = !modifier_status.value;
            }

            // Unlock button ready for next press
            if (!new_button_value && modifier_status.locked)
            {
                modifier_status.locked = false;
            }
        }

        UpdateStatus();
    }

    void UpdateStatus()
    {
        bool r = right_status;
        bool l = left_status;
        bool u = up_status;
        bool d = down_status;

        // Eliminate contradictory movements
        if (r && l)
        {
            r = false;
            l = false;
        }
        if (u && d)
        {
            u = false;
            d = false;
        }

        // Move if a key is pressed
        if (r || l || u || d)
        {
            amplitude = modifier_status.value ? modifier_scale : MAX_RANGE;
        }
        else
        {
            amplitude = 0;
        }

        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const u64 time_difference = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update).count());

        if (time_difference < 10)
        {
            // Disable analog mode if inputs are too fast
            SetGoalAngle(r, l, u, d);
            angle = goal_angle;
        }
        else
        {
            angle = GetAngle(now);
            SetGoalAngle(r, l, u, d);
        }

        last_update = now;
        CallbackStatus status{
            .type = InputType::Stick,
            .stick_status = GetStatus(),
        };
        last_x_axis_value = status.stick_status.x.raw_value;
        last_y_axis_value = status.stick_status.y.raw_value;
        TriggerOnChange(status);
    }

    void ForceUpdate() override
    {
        up->ForceUpdate();
        down->ForceUpdate();
        left->ForceUpdate();
        right->ForceUpdate();
        modifier->ForceUpdate();
    }

    void SoftUpdate()
    {
        CallbackStatus status{
            .type = InputType::Stick,
            .stick_status = GetStatus(),
        };
        if (last_x_axis_value == status.stick_status.x.raw_value &&
            last_y_axis_value == status.stick_status.y.raw_value)
        {
            return;
        }
        last_x_axis_value = status.stick_status.x.raw_value;
        last_y_axis_value = status.stick_status.y.raw_value;
        TriggerOnChange(status);
    }

    StickStatus GetStatus() const
    {
        StickStatus status{};
        status.x.properties = properties;
        status.y.properties = properties;

        if (inputSettings.emulate_analog_keyboard)
        {
            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            const float angle_ = GetAngle(now);
            status.x.raw_value = std::cos(angle_) * amplitude;
            status.y.raw_value = std::sin(angle_) * amplitude;
            return status;
        }

        status.x.raw_value = std::cos(goal_angle) * amplitude;
        status.y.raw_value = std::sin(goal_angle) * amplitude;
        return status;
    }

private:
    static constexpr AnalogProperties properties{
        .deadzone = 0.0f,
        .range = 1.0f,
        .threshold = 0.5f,
        .offset = 0.0f,
        .inverted = false,
        .toggle = false,
    };

    Button up;
    Button down;
    Button left;
    Button right;
    Button modifier;
    Button updater;
    float modifier_scale{};
    float modifier_angle{};
    float angle{};
    float goal_angle{};
    float amplitude{};
    bool up_status{};
    bool down_status{};
    bool left_status{};
    bool right_status{};
    float last_x_axis_value{};
    float last_y_axis_value{};
    ButtonStatus modifier_status{};
    std::chrono::time_point<std::chrono::steady_clock> last_update;
};

std::unique_ptr<InputDevice> StickFromButton::Create(const Common::ParamPackage & params)
{
    const std::string null_engine = Common::ParamPackage{{"engine", "null"}}.Serialize();
    std::unique_ptr<InputDevice> up = CreateInputDeviceFromString(params.Get("up", null_engine));
    std::unique_ptr<InputDevice> down = CreateInputDeviceFromString(params.Get("down", null_engine));
    std::unique_ptr<InputDevice> left = CreateInputDeviceFromString(params.Get("left", null_engine));
    std::unique_ptr<InputDevice> right = CreateInputDeviceFromString(params.Get("right", null_engine));
    std::unique_ptr<InputDevice> modifier = CreateInputDeviceFromString(params.Get("modifier", null_engine));
    std::unique_ptr<InputDevice> updater = CreateInputDeviceFromString("engine:updater,button:0");
    float modifier_scale = params.Get("modifier_scale", 0.5f);
    float modifier_angle = params.Get("modifier_angle", 5.5f);
    return std::make_unique<Stick>(std::move(up), std::move(down), std::move(left), std::move(right), std::move(modifier), std::move(updater), modifier_scale, modifier_angle);
}
