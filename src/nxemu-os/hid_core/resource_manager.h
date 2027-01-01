// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"

namespace Core {
class System;
}

namespace Core::HID {
struct FirmwareVersion;
struct VibrationDeviceHandle;
struct VibrationValue;
struct VibrationDeviceInfo;
} // namespace Core::HID

namespace Core::Timing {
struct EventType;
}

namespace Kernel {
class KEvent;
class KSharedMemory;
} // namespace Kernel

namespace SaveState {
class Archive;
}

namespace Service::HID {
class AppletResource;
class CaptureButton;
class Controller_Stubbed;
class ConsoleSixAxis;
class DebugMouse;
class DebugPad;
class Digitizer;
class Gesture;
class HidFirmwareSettings;
class HomeButton;
class Keyboard;
class Mouse;
class NPad;
class Palma;
class SevenSixAxis;
class SixAxis;
class SleepButton;
class TouchScreen;
class TouchDriver;
class TouchResource;
class UniquePad;
class NpadVibrationBase;
class NpadN64VibrationDevice;
class NpadGcVibrationDevice;
class NpadVibrationDevice;
struct HandheldConfig;

class ResourceManager {

public:
    explicit ResourceManager(Core::System& system_, std::shared_ptr<HidFirmwareSettings> settings);
    ~ResourceManager();

    void Initialize();

    std::shared_ptr<AppletResource> GetAppletResource() const;
    std::shared_ptr<CaptureButton> GetCaptureButton() const;
    std::shared_ptr<ConsoleSixAxis> GetConsoleSixAxis() const;
    std::shared_ptr<DebugMouse> GetDebugMouse() const;
    std::shared_ptr<DebugPad> GetDebugPad() const;
    std::shared_ptr<Digitizer> GetDigitizer() const;
    std::shared_ptr<Gesture> GetGesture() const;
    std::shared_ptr<HomeButton> GetHomeButton() const;
    std::shared_ptr<Keyboard> GetKeyboard() const;
    std::shared_ptr<Mouse> GetMouse() const;
    std::shared_ptr<NPad> GetNpad() const;
    std::shared_ptr<Palma> GetPalma() const;
    std::shared_ptr<SevenSixAxis> GetSevenSixAxis() const;
    std::shared_ptr<SixAxis> GetSixAxis() const;
    std::shared_ptr<SleepButton> GetSleepButton() const;
    std::shared_ptr<TouchScreen> GetTouchScreen() const;
    std::shared_ptr<UniquePad> GetUniquePad() const;

    Result CreateAppletResource(uint64_t aruid);

    Result RegisterCoreAppletResource();
    Result UnregisterCoreAppletResource();
    Result RegisterAppletResourceUserId(uint64_t aruid, bool bool_value);
    void UnregisterAppletResourceUserId(uint64_t aruid);

    Result GetSharedMemoryHandle(Kernel::KSharedMemory** out_handle, uint64_t aruid);
    void FreeAppletResourceId(uint64_t aruid);

    void EnableInput(uint64_t aruid, bool is_enabled);
    void EnableSixAxisSensor(uint64_t aruid, bool is_enabled);
    void EnablePadInput(uint64_t aruid, bool is_enabled);
    void EnableTouchScreen(uint64_t aruid, bool is_enabled);

    NpadVibrationBase* GetVibrationDevice(const Core::HID::VibrationDeviceHandle& handle);
    NpadN64VibrationDevice* GetN64VibrationDevice(const Core::HID::VibrationDeviceHandle& handle);
    NpadVibrationDevice* GetNSVibrationDevice(const Core::HID::VibrationDeviceHandle& handle);
    NpadGcVibrationDevice* GetGcVibrationDevice(const Core::HID::VibrationDeviceHandle& handle);
    Result SetAruidValidForVibration(uint64_t aruid, bool is_enabled);
    void SetForceHandheldStyleVibration(bool is_forced);
    Result IsVibrationAruidActive(uint64_t aruid, bool& is_active) const;
    Result GetVibrationDeviceInfo(Core::HID::VibrationDeviceInfo& device_info,
                                  const Core::HID::VibrationDeviceHandle& handle);
    Result SendVibrationValue(uint64_t aruid, const Core::HID::VibrationDeviceHandle& handle,
                              const Core::HID::VibrationValue& value);

    Result GetTouchScreenFirmwareVersion(Core::HID::FirmwareVersion& firmware) const;

    void UpdateControllers(std::chrono::nanoseconds ns_late);
    void UpdateNpad(std::chrono::nanoseconds ns_late);
    void UpdateMouseKeyboard(std::chrono::nanoseconds ns_late);
    void UpdateMotion(std::chrono::nanoseconds ns_late);

    void Serialize(SaveState::Archive& ar);

private:
    Result CreateAppletResourceImpl(uint64_t aruid);
    void InitializeHandheldConfig();
    void InitializeHidCommonSampler();
    void InitializeTouchScreenSampler();
    void InitializeConsoleSixAxisSampler();
    void InitializeAHidSampler();

    bool is_initialized{false};

    mutable std::recursive_mutex shared_mutex;
    std::shared_ptr<AppletResource> applet_resource{nullptr};

    mutable std::mutex input_mutex;
    Kernel::KEvent* input_event{nullptr};

    std::shared_ptr<HandheldConfig> handheld_config{nullptr};
    std::shared_ptr<HidFirmwareSettings> firmware_settings{nullptr};

    std::shared_ptr<CaptureButton> capture_button{nullptr};
    std::shared_ptr<ConsoleSixAxis> console_six_axis{nullptr};
    std::shared_ptr<DebugMouse> debug_mouse{nullptr};
    std::shared_ptr<DebugPad> debug_pad{nullptr};
    std::shared_ptr<Digitizer> digitizer{nullptr};
    std::shared_ptr<HomeButton> home_button{nullptr};
    std::shared_ptr<Keyboard> keyboard{nullptr};
    std::shared_ptr<Mouse> mouse{nullptr};
    std::shared_ptr<NPad> npad{nullptr};
    std::shared_ptr<Palma> palma{nullptr};
    std::shared_ptr<SevenSixAxis> seven_six_axis{nullptr};
    std::shared_ptr<SixAxis> six_axis{nullptr};
    std::shared_ptr<SleepButton> sleep_button{nullptr};
    std::shared_ptr<UniquePad> unique_pad{nullptr};
    std::shared_ptr<Core::Timing::EventType> npad_update_event;
    std::shared_ptr<Core::Timing::EventType> default_update_event;
    std::shared_ptr<Core::Timing::EventType> mouse_keyboard_update_event;
    std::shared_ptr<Core::Timing::EventType> motion_update_event;

    // TODO: Create these resources
    // std::shared_ptr<AudioControl> audio_control{nullptr};
    // std::shared_ptr<ButtonConfig> button_config{nullptr};
    // std::shared_ptr<Config> config{nullptr};
    // std::shared_ptr<Connection> connection{nullptr};
    // std::shared_ptr<CustomConfig> custom_config{nullptr};
    // std::shared_ptr<Digitizer> digitizer{nullptr};
    // std::shared_ptr<Hdls> hdls{nullptr};
    // std::shared_ptr<PlayReport> play_report{nullptr};
    // std::shared_ptr<Rail> rail{nullptr};

    // Touch Resources
    std::shared_ptr<Gesture> gesture{nullptr};
    std::shared_ptr<TouchScreen> touch_screen{nullptr};
    std::shared_ptr<TouchResource> touch_resource{nullptr};
    std::shared_ptr<TouchDriver> touch_driver{nullptr};
    std::shared_ptr<Core::Timing::EventType> touch_update_event{nullptr};

    Core::System& system;
    KernelHelpers::ServiceContext service_context;
};

} // namespace Service::HID
