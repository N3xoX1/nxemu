// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "drivers/android.h"
#include "yuzu_common/android/java_bridge.h"
#include <chrono>
#include <common/thread.h>
#include <cstdint>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#ifdef ANDROID
#include <jni.h>
#endif

AndroidDriver::AndroidDriver(std::string input_engine_) :
    InputEngine(std::move(input_engine_))
{
    m_vibrationThread = std::jthread([this]([[maybe_unused]] std::stop_token token) {
        Common::SetCurrentThreadName("Android_Vibration");
#ifdef ANDROID
        JNIEnv * env = GetEnvForThread();
        using namespace std::chrono_literals;
        while (!token.stop_requested())
        {
            SendVibrations(env, token);
        }
#endif
    });
}

AndroidDriver::~AndroidDriver() = default;

#ifdef ANDROID
void AndroidDriver::RegisterController(jobject j_input_device)
{
    if (j_input_device == nullptr || GetNxInputDeviceGetGUID() == nullptr)
    {
        return;
    }
    JNIEnv * env = GetEnvForThread();
    if (env == nullptr)
    {
        return;
    }
    const std::string guid = GetJString(env, static_cast<jstring>(env->CallObjectMethod(j_input_device, GetNxInputDeviceGetGUID())));
    const int32_t port = env->CallIntMethod(j_input_device, GetNxInputDeviceGetPort());
    const PadIdentifier identifier = GetIdentifier(guid, static_cast<size_t>(port));
    PreSetController(identifier);

    jobject global = env->NewGlobalRef(j_input_device);
    if (global == nullptr)
    {
        return;
    }
    jobject replaced = nullptr;
    {
        std::lock_guard lock(m_inputMutex);
        std::unordered_map<PadIdentifier, jobject>::iterator existing = m_inputDevices.find(identifier);
        if (existing != m_inputDevices.end())
        {
            if (env->IsSameObject(existing->second, j_input_device))
            {
                replaced = global;
            }
            else
            {
                replaced = existing->second;
                existing->second = global;
            }
        }
        else
        {
            m_inputDevices.emplace(identifier, global);
        }
    }
    if (replaced != nullptr)
    {
        env->DeleteGlobalRef(replaced);
    }
}
#endif

void AndroidDriver::SetButtonState(std::string guid, size_t port, int button_id, bool value)
{
    const PadIdentifier identifier = GetIdentifier(guid, port);
    PreSetController(identifier);
    SetButton(identifier, button_id, value);
}

void AndroidDriver::SetAxisPosition(std::string guid, size_t port, int axis_id, float value)
{
    const PadIdentifier identifier = GetIdentifier(guid, port);
    PreSetController(identifier);
    SetAxis(identifier, axis_id, value);
}

void AndroidDriver::SetMotionState(std::string guid, size_t port, uint64_t delta_timestamp, float gyro_x, float gyro_y, float gyro_z, float accel_x, float accel_y, float accel_z)
{
    const PadIdentifier identifier = GetIdentifier(guid, port);
    PreSetController(identifier);
    const BasicMotion motion_data{
        .gyro_x = gyro_x,
        .gyro_y = gyro_y,
        .gyro_z = gyro_z,
        .accel_x = accel_x,
        .accel_y = accel_y,
        .accel_z = accel_z,
        .delta_timestamp = delta_timestamp,
    };
    SetMotion(identifier, 0, motion_data);
}

InputDriverResult AndroidDriver::SetVibration([[maybe_unused]] const PadIdentifier & identifier, [[maybe_unused]] const VibrationStatus & vibration)
{
    m_vibrationQueue.Push(VibrationRequest{
        .identifier = identifier,
        .vibration = vibration,
    });
    return InputDriverResult::Success;
}

bool AndroidDriver::IsVibrationEnabled([[maybe_unused]] const PadIdentifier & identifier)
{
#ifdef ANDROID
    if (GetNxInputDeviceGetSupportsVibration() == nullptr)
    {
        return false;
    }
    return RunJNIOnFiber<bool>([&](JNIEnv * env) {
        std::lock_guard lock(m_inputMutex);
        std::unordered_map<PadIdentifier, jobject>::iterator device = m_inputDevices.find(identifier);
        if (device == m_inputDevices.end() || device->second == nullptr)
        {
            return false;
        }
        const jboolean supported = env->CallBooleanMethod(device->second, GetNxInputDeviceGetSupportsVibration());
        if (env->ExceptionCheck())
        {
            env->ExceptionClear();
            return false;
        }
        return supported != JNI_FALSE;
    });
#else
    return false;
#endif
}

Common::ParamPackage AndroidDriver::BuildParamPackageForAnalog(PadIdentifier identifier, int axis_x, int axis_y) const
{
    Common::ParamPackage params;
    params.Set("engine", GetEngineName());
    params.Set("port", static_cast<int>(identifier.port));
    params.Set("guid", identifier.guid.RawString());
    params.Set("axis_x", axis_x);
    params.Set("axis_y", axis_y);
    params.Set("offset_x", 0);
    params.Set("offset_y", 0);
    params.Set("invert_x", "+");

    // Android's vertical axis points the opposite way to Nintendo's
    params.Set("invert_y", "-");
    return params;
}

Common::ParamPackage AndroidDriver::BuildAnalogParamPackageForButton(PadIdentifier identifier, int32_t axis, bool invert) const
{
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", static_cast<int>(identifier.port));
    params.Set("guid", identifier.guid.RawString());
    params.Set("axis", axis);
    params.Set("threshold", "0.5");
    params.Set("invert", invert ? "-" : "+");
    return params;
}

Common::ParamPackage AndroidDriver::BuildButtonParamPackageForButton(PadIdentifier identifier, int32_t button) const
{
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", static_cast<int>(identifier.port));
    params.Set("guid", identifier.guid.RawString());
    params.Set("button", button);
    return params;
}

bool AndroidDriver::MatchVID(Common::UUID device, std::span<const std::string_view> vids) const
{
    const std::string guid = device.RawString();
    for (std::string_view vid : vids)
    {
        if (guid.find(vid) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

AnalogMapping AndroidDriver::GetAnalogMappingForDevice(const IParamPackage & params)
{
    if (!params.Has("guid") || !params.Has("port"))
    {
        return {};
    }

#ifdef ANDROID
    const PadIdentifier identifier = GetIdentifier(params.GetString("guid", ""), static_cast<size_t>(params.GetInt("port", 0)));
    jobject & j_device = m_inputDevices[identifier];
    if (j_device == nullptr)
    {
        return {};
    }

    JNIEnv * env = GetEnvForThread();
    std::set<int32_t> axes = GetDeviceAxes(env, j_device);
    if (axes.size() == 0)
    {
        return {};
    }

    AnalogMapping mapping = {};
    if (axes.find(ANDROID_AXIS_X) != axes.end() && axes.find(ANDROID_AXIS_Y) != axes.end())
    {
        mapping.insert_or_assign(NativeAnalogValues::LStick, BuildParamPackageForAnalog(identifier, ANDROID_AXIS_X, ANDROID_AXIS_Y));
    }

    if (axes.find(ANDROID_AXIS_RX) != axes.end() && axes.find(ANDROID_AXIS_RY) != axes.end())
    {
        mapping.insert_or_assign(NativeAnalogValues::RStick, BuildParamPackageForAnalog(identifier, ANDROID_AXIS_RX, ANDROID_AXIS_RY));
    }
    else if (axes.find(ANDROID_AXIS_Z) != axes.end() && axes.find(ANDROID_AXIS_RZ) != axes.end())
    {
        mapping.insert_or_assign(NativeAnalogValues::RStick, BuildParamPackageForAnalog(identifier, ANDROID_AXIS_Z, ANDROID_AXIS_RZ));
    }
    return mapping;
#else
    return {};
#endif
}

ButtonMapping AndroidDriver::GetButtonMappingForDevice(const IParamPackage & params)
{
    if (!params.Has("guid") || !params.Has("port"))
    {
        return {};
    }

#ifdef ANDROID
    const PadIdentifier identifier = GetIdentifier(params.GetString("guid", ""), static_cast<size_t>(params.GetInt("port", 0)));
    jobject & j_device = m_inputDevices[identifier];
    if (j_device == nullptr || GetNxInputDeviceHasKeys() == nullptr)
    {
        return {};
    }

    JNIEnv * env = GetEnvForThread();
    if (env == nullptr)
    {
        return {};
    }
    jintArray j_keys = env->NewIntArray(static_cast<int>(ANDROID_KEYCODE_IDS.size()));
    env->SetIntArrayRegion(j_keys, 0, static_cast<int>(ANDROID_KEYCODE_IDS.size()), ANDROID_KEYCODE_IDS.data());
    jbooleanArray j_has_keys_object = static_cast<jbooleanArray>(env->CallObjectMethod(j_device, GetNxInputDeviceHasKeys(), j_keys));
    env->DeleteLocalRef(j_keys);
    if (j_has_keys_object == nullptr)
    {
        return {};
    }
    jboolean isCopy = JNI_FALSE;
    jboolean * j_has_keys = env->GetBooleanArrayElements(j_has_keys_object, &isCopy);

    std::set<int32_t> available_keys;
    for (size_t i = 0; i < ANDROID_KEYCODE_IDS.size(); ++i)
    {
        if (j_has_keys[i])
        {
            available_keys.insert(ANDROID_KEYCODE_IDS[i]);
        }
    }
    env->ReleaseBooleanArrayElements(j_has_keys_object, j_has_keys, JNI_ABORT);
    env->DeleteLocalRef(j_has_keys_object);

    std::set<int32_t> axes = GetDeviceAxes(env, j_device);

    ButtonMapping mapping = {};
    if (axes.find(ANDROID_AXIS_HAT_X) != axes.end() && axes.find(ANDROID_AXIS_HAT_Y) != axes.end())
    {
        mapping.insert_or_assign(NativeButtonValues::DUp, BuildAnalogParamPackageForButton(identifier, ANDROID_AXIS_HAT_Y, true));
        mapping.insert_or_assign(NativeButtonValues::DDown, BuildAnalogParamPackageForButton(identifier, ANDROID_AXIS_HAT_Y, false));
        mapping.insert_or_assign(NativeButtonValues::DLeft, BuildAnalogParamPackageForButton(identifier, ANDROID_AXIS_HAT_X, true));
        mapping.insert_or_assign(NativeButtonValues::DRight, BuildAnalogParamPackageForButton(identifier, ANDROID_AXIS_HAT_X, false));
    }
    else if (available_keys.find(ANDROID_KEYCODE_DPAD_UP) != available_keys.end() &&
             available_keys.find(ANDROID_KEYCODE_DPAD_DOWN) != available_keys.end() &&
             available_keys.find(ANDROID_KEYCODE_DPAD_LEFT) != available_keys.end() &&
             available_keys.find(ANDROID_KEYCODE_DPAD_RIGHT) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::DUp, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_DPAD_UP));
        mapping.insert_or_assign(NativeButtonValues::DDown, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_DPAD_DOWN));
        mapping.insert_or_assign(NativeButtonValues::DLeft, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_DPAD_LEFT));
        mapping.insert_or_assign(NativeButtonValues::DRight, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_DPAD_RIGHT));
    }

    if (axes.find(ANDROID_AXIS_LTRIGGER) != axes.end())
    {
        mapping.insert_or_assign(NativeButtonValues::ZL, BuildAnalogParamPackageForButton(identifier, ANDROID_AXIS_LTRIGGER, false));
    }
    else if (available_keys.find(ANDROID_KEYCODE_BUTTON_L2) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::ZL, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_L2));
    }

    if (axes.find(ANDROID_AXIS_RTRIGGER) != axes.end())
    {
        mapping.insert_or_assign(NativeButtonValues::ZR, BuildAnalogParamPackageForButton(identifier, ANDROID_AXIS_RTRIGGER, false));
    }
    else if (available_keys.find(ANDROID_KEYCODE_BUTTON_R2) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::ZR, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_R2));
    }

    if (available_keys.find(ANDROID_KEYCODE_BUTTON_A) != available_keys.end())
    {
        mapping.insert_or_assign(MatchVID(identifier.guid, FLIPPED_AB_VIDS) ? NativeButtonValues::B : NativeButtonValues::A, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_A));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_B) != available_keys.end())
    {
        mapping.insert_or_assign(MatchVID(identifier.guid, FLIPPED_AB_VIDS) ? NativeButtonValues::A : NativeButtonValues::B, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_B));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_X) != available_keys.end())
    {
        mapping.insert_or_assign(MatchVID(identifier.guid, FLIPPED_XY_VIDS) ? NativeButtonValues::Y : NativeButtonValues::X, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_X));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_Y) != available_keys.end())
    {
        mapping.insert_or_assign(MatchVID(identifier.guid, FLIPPED_XY_VIDS) ? NativeButtonValues::X : NativeButtonValues::Y, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_Y));
    }

    if (available_keys.find(ANDROID_KEYCODE_BUTTON_L1) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::L, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_L1));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_R1) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::R, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_R1));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_THUMBL) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::LStick, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_THUMBL));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_THUMBR) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::RStick, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_THUMBR));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_START) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::Plus, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_START));
    }
    if (available_keys.find(ANDROID_KEYCODE_BUTTON_SELECT) != available_keys.end())
    {
        mapping.insert_or_assign(NativeButtonValues::Minus, BuildButtonParamPackageForButton(identifier, ANDROID_KEYCODE_BUTTON_SELECT));
    }
    return mapping;
#else
    return {};
#endif
}

ButtonNames AndroidDriver::GetUIName([[maybe_unused]] const IParamPackage & params) const
{
    return ButtonNames::Value;
}

#ifdef ANDROID
std::set<int32_t> AndroidDriver::GetDeviceAxes(JNIEnv * env, jobject & j_device) const
{
    std::set<int32_t> axes;
    if (env == nullptr || j_device == nullptr || GetNxInputDeviceGetAxes() == nullptr ||
        GetIntegerIntValue() == nullptr)
    {
        return axes;
    }
    jobjectArray j_axes = static_cast<jobjectArray>(env->CallObjectMethod(j_device, GetNxInputDeviceGetAxes()));
    if (env->ExceptionCheck())
    {
        env->ExceptionClear();
    }
    if (j_axes == nullptr)
    {
        return axes;
    }
    const jsize count = env->GetArrayLength(j_axes);
    for (jsize i = 0; i < count; ++i)
    {
        jobject axis = env->GetObjectArrayElement(j_axes, i);
        if (axis != nullptr)
        {
            axes.insert(env->CallIntMethod(axis, GetIntegerIntValue()));
            if (env->ExceptionCheck())
            {
                env->ExceptionClear();
            }
            env->DeleteLocalRef(axis);
        }
    }
    env->DeleteLocalRef(j_axes);
    return axes;
}
#endif

std::vector<Common::ParamPackage> AndroidDriver::GetInputDevices() const
{
#ifdef ANDROID
    std::vector<Common::ParamPackage> devices;
    JNIEnv * env = GetEnvForThread();
    if (env == nullptr || GetNxInputDeviceGetName() == nullptr)
    {
        return devices;
    }
    std::vector<std::pair<PadIdentifier, jobject>> devices_snapshot;
    {
        std::lock_guard lock(m_inputMutex);
        devices_snapshot.reserve(m_inputDevices.size());
        for (const std::pair<const PadIdentifier, jobject> & device : m_inputDevices)
        {
            if (device.second == nullptr)
            {
                continue;
            }
            jobject local = env->NewLocalRef(device.second);
            if (local != nullptr)
            {
                devices_snapshot.emplace_back(device.first, local);
            }
        }
    }
    for (const std::pair<PadIdentifier, jobject> & device : devices_snapshot)
    {
        const PadIdentifier & key = device.first;
        const jobject value = device.second;
        jstring name_object = static_cast<jstring>(env->CallObjectMethod(value, GetNxInputDeviceGetName()));
        std::string name = GetJString(env, name_object) + " " + std::to_string(key.port);
        if (name_object != nullptr)
        {
            env->DeleteLocalRef(name_object);
        }
        if (env->ExceptionCheck())
        {
            env->ExceptionClear();
        }
        devices.emplace_back(Common::ParamPackage{
            {"engine", GetEngineName()},
            {"display", std::move(name)},
            {"guid", key.guid.RawString()},
            {"port", std::to_string(key.port)},
        });
        env->DeleteLocalRef(value);
    }
    return devices;
#else
    return {};
#endif
}

PadIdentifier AndroidDriver::GetIdentifier(const std::string & guid, size_t port) const
{
    return {
        .guid = Common::UUID{guid},
        .port = port,
        .pad = 0,
    };
}

#ifdef ANDROID
void AndroidDriver::SendVibrations(JNIEnv * env, std::stop_token token)
{
    VibrationRequest request = m_vibrationQueue.PopWait(token);
    if (token.stop_requested() || env == nullptr || GetNxInputDeviceVibrate() == nullptr)
    {
        return;
    }
    jobject device = nullptr;
    {
        std::lock_guard lock(m_inputMutex);
        std::unordered_map<PadIdentifier, jobject>::iterator found = m_inputDevices.find(request.identifier);
        if (found == m_inputDevices.end() || found->second == nullptr)
        {
            return;
        }
        device = env->NewLocalRef(found->second);
    }
    if (device == nullptr)
    {
        return;
    }
    const float average_intensity = static_cast<float>((request.vibration.high_amplitude + request.vibration.low_amplitude) / 2.0);
    env->CallVoidMethod(device, GetNxInputDeviceVibrate(), average_intensity);
    if (env->ExceptionCheck())
    {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(device);
}
#endif
