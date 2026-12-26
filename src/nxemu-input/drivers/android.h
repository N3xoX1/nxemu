// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "input_engine.h"
#include "threadsafe_queue.h"
#include <array>
#include <cstdint>
#include <mutex>
#include <set>
#include <span>
#include <string_view>

#ifdef ANDROID
#include <jni.h>
#endif

class AndroidDriver final : public InputEngine
{
public:
    explicit AndroidDriver(std::string input_engine_);

    ~AndroidDriver() override;

#ifdef ANDROID
    void RegisterController(jobject j_input_device);
#endif

    void SetButtonState(std::string guid, size_t port, int button_id, bool value);

    void SetAxisPosition(std::string guid, size_t port, int axis_id, float value);

    void SetMotionState(std::string guid, size_t port, uint64_t delta_timestamp, float gyro_x, float gyro_y, float gyro_z, float accel_x, float accel_y, float accel_z);

    InputDriverResult SetVibration(const PadIdentifier & identifier, const VibrationStatus & vibration) override;

    bool IsVibrationEnabled(const PadIdentifier & identifier) override;

    std::vector<Common::ParamPackage> GetInputDevices() const override;

#ifdef ANDROID
    std::set<int32_t> GetDeviceAxes(JNIEnv * env, jobject & j_device) const;
#endif

    Common::ParamPackage BuildParamPackageForAnalog(PadIdentifier identifier, int axis_x, int axis_y) const;
    Common::ParamPackage BuildAnalogParamPackageForButton(PadIdentifier identifier, int32_t axis, bool invert) const;
    Common::ParamPackage BuildButtonParamPackageForButton(PadIdentifier identifier, int32_t button) const;
    bool MatchVID(Common::UUID device, std::span<const std::string_view> vids) const;
    AnalogMapping GetAnalogMappingForDevice(const IParamPackage & params) override;
    ButtonMapping GetButtonMappingForDevice(const IParamPackage & params) override;
    ButtonNames GetUIName(const IParamPackage & params) const override;

private:
#ifdef ANDROID
    std::unordered_map<PadIdentifier, jobject> m_inputDevices;
    mutable std::mutex m_inputMutex;
#endif

    PadIdentifier GetIdentifier(const std::string & guid, size_t port) const;

#ifdef ANDROID
    void SendVibrations(JNIEnv * env, std::stop_token token);
#endif

    static constexpr int32_t ANDROID_AXIS_X = 0;
    static constexpr int32_t ANDROID_AXIS_Y = 1;
    static constexpr int32_t ANDROID_AXIS_Z = 11;
    static constexpr int32_t ANDROID_AXIS_RX = 12;
    static constexpr int32_t ANDROID_AXIS_RY = 13;
    static constexpr int32_t ANDROID_AXIS_RZ = 14;
    static constexpr int32_t ANDROID_AXIS_HAT_X = 15;
    static constexpr int32_t ANDROID_AXIS_HAT_Y = 16;
    static constexpr int32_t ANDROID_AXIS_LTRIGGER = 17;
    static constexpr int32_t ANDROID_AXIS_RTRIGGER = 18;

    static constexpr int32_t ANDROID_KEYCODE_DPAD_UP = 19;
    static constexpr int32_t ANDROID_KEYCODE_DPAD_DOWN = 20;
    static constexpr int32_t ANDROID_KEYCODE_DPAD_LEFT = 21;
    static constexpr int32_t ANDROID_KEYCODE_DPAD_RIGHT = 22;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_A = 96;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_B = 97;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_X = 99;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_Y = 100;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_L1 = 102;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_R1 = 103;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_L2 = 104;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_R2 = 105;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_THUMBL = 106;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_THUMBR = 107;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_START = 108;
    static constexpr int32_t ANDROID_KEYCODE_BUTTON_SELECT = 109;
    static constexpr std::array<int32_t, 16> ANDROID_KEYCODE_IDS{
        ANDROID_KEYCODE_DPAD_UP,
        ANDROID_KEYCODE_DPAD_DOWN,
        ANDROID_KEYCODE_DPAD_LEFT,
        ANDROID_KEYCODE_DPAD_RIGHT,
        ANDROID_KEYCODE_BUTTON_A,
        ANDROID_KEYCODE_BUTTON_B,
        ANDROID_KEYCODE_BUTTON_X,
        ANDROID_KEYCODE_BUTTON_Y,
        ANDROID_KEYCODE_BUTTON_L1,
        ANDROID_KEYCODE_BUTTON_R1,
        ANDROID_KEYCODE_BUTTON_L2,
        ANDROID_KEYCODE_BUTTON_R2,
        ANDROID_KEYCODE_BUTTON_THUMBL,
        ANDROID_KEYCODE_BUTTON_THUMBR,
        ANDROID_KEYCODE_BUTTON_START,
        ANDROID_KEYCODE_BUTTON_SELECT,
    };

    static constexpr std::string_view SONY_VID{"054c"};
    static constexpr std::string_view NINTENDO_VID{"057e"};
    static constexpr std::string_view RAZER_VID{"1532"};
    static constexpr std::string_view REDMAGIC_VID{"3537"};
    static constexpr std::string_view BACKBONE_LABS_VID{"358a"};
    static constexpr std::string_view XBOX_VID{"045e"};
    static constexpr std::array<std::string_view, 6> FLIPPED_AB_VIDS{SONY_VID, NINTENDO_VID, RAZER_VID, REDMAGIC_VID, BACKBONE_LABS_VID, XBOX_VID};
    static constexpr std::array<std::string_view, 5> FLIPPED_XY_VIDS{SONY_VID, RAZER_VID, REDMAGIC_VID, BACKBONE_LABS_VID, XBOX_VID};

    Common::SPSCQueue<VibrationRequest, true> m_vibrationQueue;
    std::jthread m_vibrationThread;
};
