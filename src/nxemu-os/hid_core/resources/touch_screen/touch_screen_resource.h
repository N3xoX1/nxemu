// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>

#include <cstdint>
#include "hid_core/point.h"
#include "core/hle/result.h"
#include "hid_core/hid_types.h"
#include "hid_core/resources/touch_screen/gesture_handler.h"
#include "hid_core/resources/touch_screen/touch_types.h"

namespace Core {
class System;
}

namespace Core::Timing {
struct EventType;
}

namespace Kernel {
class KEvent;
} // namespace Kernel

namespace Service::Set {
class ISystemSettingsServer;
}

namespace SaveState {
class Archive;
}

namespace Service::HID {
class AppletResource;
class TouchSharedMemoryManager;
class TouchDriver;
struct HandheldConfig;

class TouchResource {
public:
    TouchResource(Core::System& system_);
    ~TouchResource();

    Result ActivateTouch();
    Result ActivateTouch(uint64_t aruid);

    Result ActivateGesture();
    Result ActivateGesture(uint64_t aruid, uint32_t basic_gesture_id);

    Result DeactivateTouch();
    Result DeactivateGesture();

    bool IsTouchActive() const;
    bool IsGestureActive() const;

    void SetTouchDriver(std::shared_ptr<TouchDriver> driver);
    void SetAppletResource(std::shared_ptr<AppletResource> shared, std::recursive_mutex* mutex);
    void SetInputEvent(Kernel::KEvent* event, std::mutex* mutex);
    void SetHandheldConfig(std::shared_ptr<HandheldConfig> config);
    void SetTimerEvent(std::shared_ptr<Core::Timing::EventType> event);

    Result SetTouchScreenAutoPilotState(const AutoPilotState& auto_pilot_state);
    Result UnsetTouchScreenAutoPilotState();

    Result RequestNextTouchInput();
    Result RequestNextDummyInput();

    Result ProcessTouchScreenAutoTune();
    void SetTouchScreenMagnification(float point1_x, float point1_y, float point2_x, float point2_y);
    Result SetTouchScreenResolution(uint32_t width, uint32_t height, uint64_t aruid);

    Result SetTouchScreenConfiguration(
        const Core::HID::TouchScreenConfigurationForNx& touch_configuration, uint64_t aruid);
    Result GetTouchScreenConfiguration(
        Core::HID::TouchScreenConfigurationForNx& out_touch_configuration, uint64_t aruid) const;

    Result SetTouchScreenDefaultConfiguration(
        const Core::HID::TouchScreenConfigurationForNx& touch_configuration);
    Result GetTouchScreenDefaultConfiguration(
        Core::HID::TouchScreenConfigurationForNx& out_touch_configuration) const;

    void OnTouchUpdate(int64_t timestamp);

    void Serialize(SaveState::Archive& ar);

private:
    Result Finalize();

    void StorePreviousTouchState(TouchScreenState& out_previous_touch,
                                 TouchFingerMap& out_finger_map,
                                 const TouchScreenState& current_touch,
                                 bool is_touch_enabled) const;
    void ReadTouchInput();

    void SanitizeInput(TouchScreenState& state) const;

    int32_t global_ref_counter{};
    int32_t gesture_ref_counter{};
    int32_t touch_ref_counter{};
    bool is_initalized{};
    uint64_t sample_number{};

    // External resources
    std::shared_ptr<Core::Timing::EventType> timer_event{nullptr};
    std::shared_ptr<TouchDriver> touch_driver{nullptr};
    std::shared_ptr<AppletResource> applet_resource{nullptr};
    std::recursive_mutex* shared_mutex{nullptr};
    std::shared_ptr<HandheldConfig> handheld_config{nullptr};
    Kernel::KEvent* input_event{nullptr};
    std::mutex* input_mutex{nullptr};

    // Internal state
    TouchScreenState current_touch_state{};
    TouchScreenState previous_touch_state{};
    GestureState gesture_state{};
    bool is_auto_pilot_initialized{};
    AutoPilotState auto_pilot{};
    GestureHandler gesture_handler{};
    std::array<TouchAruidData, 0x20> aruid_data{};
    Common::Point<float> magnification{1.0f, 1.0f};
    Common::Point<float> offset{0.0f, 0.0f};
    Core::HID::TouchScreenModeForNx default_touch_screen_mode{
        Core::HID::TouchScreenModeForNx::Finger};

    Core::System& system;
    std::shared_ptr<Service::Set::ISystemSettingsServer> m_set_sys;
};

} // namespace Service::HID
