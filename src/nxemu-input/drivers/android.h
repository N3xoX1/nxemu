// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "input_engine.h"
#include <array>
#include <mutex>
#include <set>
#include <span>
#include <string_view>
#include <yuzu_common/threadsafe_queue.h>

#ifdef ANDROID
#include <jni.h>
#endif

/**
 * A virtual controller that is always assigned to the game input
 */
class AndroidDriver final : public InputEngine
{
public:
    explicit AndroidDriver(std::string input_engine_);

    ~AndroidDriver() override;

#ifdef ANDROID
    /**
     * Registers controller number to accept new inputs.
     * @param j_input_device YuzuInputDevice object from the Android frontend to register.
     */
    void RegisterController(jobject j_input_device);
#endif

    /**
     * Sets the status of a button on a specific controller.
     * @param guid 32 character hexadecimal string consisting of the controller's PID+VID.
     * @param port Port determined by controller connection order.
     * @param button_id The Android Keycode corresponding to this event.
     * @param value Whether the button is pressed or not.
     */
    void SetButtonState(std::string guid, size_t port, int button_id, bool value);

    /**
     * Sets the status of an axis on a specific controller.
     * @param guid 32 character hexadecimal string consisting of the controller's PID+VID.
     * @param port Port determined by controller connection order.
     * @param axis_id The Android axis ID corresponding to this event.
     * @param value Value along the given axis.
     */
    void SetAxisPosition(std::string guid, size_t port, int axis_id, float value);

    /**
     * Sets the status of the motion sensor on a specific controller
     * @param guid 32 character hexadecimal string consisting of the controller's PID+VID.
     * @param port Port determined by controller connection order.
     * @param delta_timestamp Time passed since the last read.
     * @param gyro_x,gyro_y,gyro_z Gyro sensor readings.
     * @param accel_x,accel_y,accel_z Accelerometer sensor readings.
     */
    void SetMotionState(std::string guid, size_t port, u64 delta_timestamp, float gyro_x, float gyro_y, float gyro_z, float accel_x, float accel_y, float accel_z);

    InputDriverResult SetVibration(const PadIdentifier & identifier, const VibrationStatus & vibration) override;

    bool IsVibrationEnabled(const PadIdentifier & identifier) override;

    std::vector<Common::ParamPackage> GetInputDevices() const override;

    /**
     * Gets the axes reported by the YuzuInputDevice.
     * @param env JNI environment pointer.
     * @param j_device YuzuInputDevice from the Android frontend.
     * @return Set of the axes reported by the underlying Android InputDevice
     */
#ifdef ANDROID
    std::set<s32> GetDeviceAxes(JNIEnv * env, jobject & j_device) const;
#endif

    Common::ParamPackage BuildParamPackageForAnalog(PadIdentifier identifier, int axis_x, int axis_y) const;
    Common::ParamPackage BuildAnalogParamPackageForButton(PadIdentifier identifier, s32 axis, bool invert) const;
    Common::ParamPackage BuildButtonParamPackageForButton(PadIdentifier identifier, s32 button) const;
    bool MatchVID(Common::UUID device, std::span<const std::string_view> vids) const;
    AnalogMapping GetAnalogMappingForDevice(const IParamPackage & params) override;
    ButtonMapping GetButtonMappingForDevice(const IParamPackage & params) override;
    ButtonNames GetUIName(const IParamPackage & params) const override;

private:
#ifdef ANDROID
    std::unordered_map<PadIdentifier, jobject> m_inputDevices;
    mutable std::mutex m_inputMutex;
#endif

    /// Returns the correct identifier corresponding to the player index
    PadIdentifier GetIdentifier(const std::string & guid, size_t port) const;

    /// Takes all vibrations from the queue and sends the command to the controller
#ifdef ANDROID
    void SendVibrations(JNIEnv * env, std::stop_token token);
#endif

    static constexpr s32 ANDROID_AXIS_X = 0;
    static constexpr s32 ANDROID_AXIS_Y = 1;
    static constexpr s32 ANDROID_AXIS_Z = 11;
    static constexpr s32 ANDROID_AXIS_RX = 12;
    static constexpr s32 ANDROID_AXIS_RY = 13;
    static constexpr s32 ANDROID_AXIS_RZ = 14;
    static constexpr s32 ANDROID_AXIS_HAT_X = 15;
    static constexpr s32 ANDROID_AXIS_HAT_Y = 16;
    static constexpr s32 ANDROID_AXIS_LTRIGGER = 17;
    static constexpr s32 ANDROID_AXIS_RTRIGGER = 18;

    static constexpr s32 ANDROID_KEYCODE_DPAD_UP = 19;
    static constexpr s32 ANDROID_KEYCODE_DPAD_DOWN = 20;
    static constexpr s32 ANDROID_KEYCODE_DPAD_LEFT = 21;
    static constexpr s32 ANDROID_KEYCODE_DPAD_RIGHT = 22;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_A = 96;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_B = 97;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_X = 99;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_Y = 100;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_L1 = 102;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_R1 = 103;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_L2 = 104;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_R2 = 105;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_THUMBL = 106;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_THUMBR = 107;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_START = 108;
    static constexpr s32 ANDROID_KEYCODE_BUTTON_SELECT = 109;
    static constexpr std::array<s32, 16> ANDROID_KEYCODE_IDS{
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

    /// Queue of vibration request to controllers
    Common::SPSCQueue<VibrationRequest, true> m_vibrationQueue;
    std::jthread m_vibrationThread;
};
