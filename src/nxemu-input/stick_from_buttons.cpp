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
    static constexpr float BUTTON_STICK_MAX_RANGE = 32766.0f / 32767.0f;
    static constexpr float TAU = Common::PI * 2.0f;
    // Use wider angle to ease the transition.
    static constexpr float BUTTON_STICK_APERTURE = TAU * 0.15f;

    using Button = std::unique_ptr<InputDevice>;

    Stick(Button up_, Button down_, Button left_, Button right_, Button modifier_, Button updater_, float modifier_scale_, float modifier_angle_) :
        m_up(std::move(up_)),
        m_down(std::move(down_)),
        m_left(std::move(left_)),
        m_right(std::move(right_)),
        m_modifier(std::move(modifier_)),
        m_updater(std::move(updater_)),
        m_modifierScale(modifier_scale_),
        m_modifierAngle(modifier_angle_)
    {
        m_up->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateUpButtonStatus(callback_);
            },
        });
        m_down->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateDownButtonStatus(callback_);
            },
        });
        m_left->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateLeftButtonStatus(callback_);
            },
        });
        m_right->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateRightButtonStatus(callback_);
            },
        });
        m_modifier->SetCallback({
            .on_change = [this](const CallbackStatus & callback_) {
                UpdateModButtonStatus(callback_);
            },
        });
        m_updater->SetCallback({
            .on_change = [this]([[maybe_unused]] const CallbackStatus & callback_) { SoftUpdate(); },
        });
        m_lastXAxisValue = 0.0f;
        m_lastYAxisValue = 0.0f;
    }

    bool IsAngleGreater(float old_angle, float new_angle) const
    {
        const float top_limit = new_angle + BUTTON_STICK_APERTURE;
        return (old_angle > new_angle && old_angle <= top_limit) || (old_angle + TAU > new_angle && old_angle + TAU <= top_limit);
    }

    bool IsAngleSmaller(float old_angle, float new_angle) const
    {
        const float bottom_limit = new_angle - BUTTON_STICK_APERTURE;
        return (old_angle >= bottom_limit && old_angle < new_angle) || (old_angle - TAU >= bottom_limit && old_angle - TAU < new_angle);
    }

    float GetAngle(std::chrono::time_point<std::chrono::steady_clock> now) const
    {
        float new_angle = m_angle;

        float time_difference = static_cast<float>(std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastUpdate).count());
        time_difference /= 1000.0f;
        if (time_difference > 0.5f)
        {
            time_difference = 0.5f;
        }

        if (IsAngleGreater(new_angle, m_goalAngle))
        {
            new_angle -= m_modifierAngle * time_difference;
            if (new_angle < 0)
            {
                new_angle += TAU;
            }
            if (!IsAngleGreater(new_angle, m_goalAngle))
            {
                return m_goalAngle;
            }
        }
        else if (IsAngleSmaller(new_angle, m_goalAngle))
        {
            new_angle += m_modifierAngle * time_difference;
            if (new_angle >= TAU)
            {
                new_angle -= TAU;
            }
            if (!IsAngleSmaller(new_angle, m_goalAngle))
            {
                return m_goalAngle;
            }
        }
        else
        {
            return m_goalAngle;
        }
        return new_angle;
    }

    void SetGoalAngle(bool r, bool l, bool u, bool d)
    {
        // Move to the right
        if (r && !u && !d)
        {
            m_goalAngle = 0.0f;
        }

        // Move to the upper right
        if (r && u && !d)
        {
            m_goalAngle = Common::PI * 0.25f;
        }

        // Move up
        if (u && !l && !r)
        {
            m_goalAngle = Common::PI * 0.5f;
        }

        // Move to the upper left
        if (l && u && !d)
        {
            m_goalAngle = Common::PI * 0.75f;
        }

        // Move to the left
        if (l && !u && !d)
        {
            m_goalAngle = Common::PI;
        }

        // Move to the bottom left
        if (l && !u && d)
        {
            m_goalAngle = Common::PI * 1.25f;
        }

        // Move down
        if (d && !l && !r)
        {
            m_goalAngle = Common::PI * 1.5f;
        }

        // Move to the bottom right
        if (r && !u && d)
        {
            m_goalAngle = Common::PI * 1.75f;
        }
    }

    void UpdateUpButtonStatus(const CallbackStatus & button_callback)
    {
        m_upStatus = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateDownButtonStatus(const CallbackStatus & button_callback)
    {
        m_downStatus = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateLeftButtonStatus(const CallbackStatus & button_callback)
    {
        m_leftStatus = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateRightButtonStatus(const CallbackStatus & button_callback)
    {
        m_rightStatus = button_callback.button_status.value;
        UpdateStatus();
    }

    void UpdateModButtonStatus(const CallbackStatus & button_callback)
    {
        const ButtonStatus & new_status = button_callback.button_status;
        const bool new_button_value = new_status.inverted ? !new_status.value : new_status.value;
        m_modifierStatus.toggle = new_status.toggle;

        // Update button status with current
        if (!m_modifierStatus.toggle)
        {
            m_modifierStatus.locked = false;
            if (m_modifierStatus.value != new_button_value)
            {
                m_modifierStatus.value = new_button_value;
            }
        }
        else
        {
            // Toggle button and lock status
            if (new_button_value && !m_modifierStatus.locked)
            {
                m_modifierStatus.locked = true;
                m_modifierStatus.value = !m_modifierStatus.value;
            }

            // Unlock button ready for next press
            if (!new_button_value && m_modifierStatus.locked)
            {
                m_modifierStatus.locked = false;
            }
        }

        UpdateStatus();
    }

    void UpdateStatus()
    {
        bool r = m_rightStatus;
        bool l = m_leftStatus;
        bool u = m_upStatus;
        bool d = m_downStatus;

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
            m_amplitude = m_modifierStatus.value ? m_modifierScale : BUTTON_STICK_MAX_RANGE;
        }
        else
        {
            m_amplitude = 0;
        }

        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const u64 time_difference = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastUpdate).count());

        if (time_difference < 10)
        {
            // Disable analog mode if inputs are too fast
            SetGoalAngle(r, l, u, d);
            m_angle = m_goalAngle;
        }
        else
        {
            m_angle = GetAngle(now);
            SetGoalAngle(r, l, u, d);
        }

        m_lastUpdate = now;
        CallbackStatus status{
            .type = InputType::Stick,
            .stick_status = GetStatus(),
        };
        m_lastXAxisValue = status.stick_status.x.raw_value;
        m_lastYAxisValue = status.stick_status.y.raw_value;
        TriggerOnChange(status);
    }

    void ForceUpdate() override
    {
        m_up->ForceUpdate();
        m_down->ForceUpdate();
        m_left->ForceUpdate();
        m_right->ForceUpdate();
        m_modifier->ForceUpdate();
    }

    void SoftUpdate()
    {
        CallbackStatus status{
            .type = InputType::Stick,
            .stick_status = GetStatus(),
        };
        if (m_lastXAxisValue == status.stick_status.x.raw_value &&
            m_lastYAxisValue == status.stick_status.y.raw_value)
        {
            return;
        }
        m_lastXAxisValue = status.stick_status.x.raw_value;
        m_lastYAxisValue = status.stick_status.y.raw_value;
        TriggerOnChange(status);
    }

    StickStatus GetStatus() const
    {
        StickStatus status{};
        status.x.properties = BUTTON_STICK_PROPERTIES;
        status.y.properties = BUTTON_STICK_PROPERTIES;

        if (inputSettings.emulate_analog_keyboard)
        {
            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            const float angle_ = GetAngle(now);
            status.x.raw_value = std::cos(angle_) * m_amplitude;
            status.y.raw_value = std::sin(angle_) * m_amplitude;
            return status;
        }

        status.x.raw_value = std::cos(m_goalAngle) * m_amplitude;
        status.y.raw_value = std::sin(m_goalAngle) * m_amplitude;
        return status;
    }

private:
    static constexpr AnalogProperties BUTTON_STICK_PROPERTIES{
        .deadzone = 0.0f,
        .range = 1.0f,
        .threshold = 0.5f,
        .offset = 0.0f,
        .inverted = false,
        .toggle = false,
    };

    Button m_up;
    Button m_down;
    Button m_left;
    Button m_right;
    Button m_modifier;
    Button m_updater;
    float m_modifierScale{};
    float m_modifierAngle{};
    float m_angle{};
    float m_goalAngle{};
    float m_amplitude{};
    bool m_upStatus{};
    bool m_downStatus{};
    bool m_leftStatus{};
    bool m_rightStatus{};
    float m_lastXAxisValue{};
    float m_lastYAxisValue{};
    ButtonStatus m_modifierStatus{};
    std::chrono::time_point<std::chrono::steady_clock> m_lastUpdate;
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
