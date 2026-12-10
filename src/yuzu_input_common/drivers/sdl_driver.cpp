// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

#include "nxemu-input/input_settings.h"
#include "yuzu_input_common/drivers/sdl_driver.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/math_util.h"
#include "yuzu_common/param_package.h"
#include "yuzu_common/thread.h"
#include "yuzu_common/vector_math.h"

namespace InputCommon
{

namespace
{
Common::UUID GetGUID(SDL_Joystick * joystick)
{
    const SDL_GUID guid = SDL_GetJoystickGUID(joystick);
    std::array<u8, 16> data{};
    std::memcpy(data.data(), guid.data, sizeof(data));
    // Clear controller name crc
    std::memset(data.data() + 2, 0, sizeof(u16));
    return Common::UUID{data};
}

/// Finds what drives a gamepad button or axis. Unmapped outputs give an empty binding.
SDL_GamepadBinding GetBinding(SDL_Gamepad * controller, SDL_GamepadBindingType output_type,
                              int output)
{
    SDL_GamepadBinding result{};
    int count = 0;
    SDL_GamepadBinding ** bindings = SDL_GetGamepadBindings(controller, &count);
    if (bindings == nullptr)
    {
        return result;
    }
    for (int i = 0; i < count; ++i)
    {
        const SDL_GamepadBinding & binding = *bindings[i];
        if (binding.output_type != output_type)
        {
            continue;
        }
        const int bound = output_type == SDL_GAMEPAD_BINDTYPE_BUTTON
                              ? static_cast<int>(binding.output.button)
                              : static_cast<int>(binding.output.axis.axis);
        if (bound == output)
        {
            result = binding;
            break;
        }
    }
    SDL_free(bindings);
    return result;
}

SDL_GamepadBinding GetBindForButton(SDL_Gamepad * controller, SDL_GamepadButton button)
{
    return GetBinding(controller, SDL_GAMEPAD_BINDTYPE_BUTTON, button);
}

SDL_GamepadBinding GetBindForAxis(SDL_Gamepad * controller, SDL_GamepadAxis axis)
{
    return GetBinding(controller, SDL_GAMEPAD_BINDTYPE_AXIS, axis);
}
} // Anonymous namespace

static bool SDLCALL SDLEventWatcher(void * user_data, SDL_Event * event)
{
    auto * const sdl_state = static_cast<SDLDriver *>(user_data);

    sdl_state->HandleGameControllerEvent(*event);

    return true;
}

class SDLJoystick
{
public:
    SDLJoystick(Common::UUID guid_, int port_, SDL_Joystick * joystick,
                SDL_Gamepad * game_controller) :
        guid{guid_}, port{port_}, sdl_joystick{joystick, &SDL_CloseJoystick},
        sdl_controller{game_controller, &SDL_CloseGamepad}
    {
        EnableMotion();
    }

    void EnableMotion()
    {
        if (!sdl_controller)
        {
            return;
        }
        SDL_Gamepad * controller = sdl_controller.get();
        if (HasMotion())
        {
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_ACCEL, false);
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_GYRO, false);
        }
        has_accel = SDL_GamepadHasSensor(controller, SDL_SENSOR_ACCEL);
        has_gyro = SDL_GamepadHasSensor(controller, SDL_SENSOR_GYRO);
        if (has_accel)
        {
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_ACCEL, true);
        }
        if (has_gyro)
        {
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_GYRO, true);
        }
    }

    bool HasMotion() const
    {
        return has_gyro || has_accel;
    }

    bool UpdateMotion(SDL_GamepadSensorEvent event)
    {
        constexpr float gravity_constant = 9.80665f;
        std::scoped_lock lock{mutex};
        // Event timestamps are in nanoseconds
        const u64 time_difference = event.timestamp - last_motion_update;
        last_motion_update = event.timestamp;
        switch (event.sensor)
        {
        case SDL_SENSOR_ACCEL:
        {
            motion.accel_x = -event.data[0] / gravity_constant;
            motion.accel_y = event.data[2] / gravity_constant;
            motion.accel_z = -event.data[1] / gravity_constant;
            break;
        }
        case SDL_SENSOR_GYRO:
        {
            motion.gyro_x = event.data[0] / (Common::PI * 2);
            motion.gyro_y = -event.data[2] / (Common::PI * 2);
            motion.gyro_z = event.data[1] / (Common::PI * 2);
            break;
        }
        }

        // Ignore duplicated timestamps
        if (time_difference == 0)
        {
            return false;
        }

        // Motion data is invalid
        if (motion.accel_x == 0 && motion.gyro_x == 0 && motion.accel_y == 0 &&
            motion.gyro_y == 0 && motion.accel_z == 0 && motion.gyro_z == 0)
        {
            if (motion_error_count++ < 200)
            {
                return false;
            }
            // Try restarting the sensor
            motion_error_count = 0;
            EnableMotion();
            return false;
        }

        motion_error_count = 0;
        motion.delta_timestamp = time_difference / 1000;
        return true;
    }

    const BasicMotion & GetMotion() const
    {
        return motion;
    }

    bool RumblePlay(const Common::Input::VibrationStatus vibration)
    {
        constexpr u32 rumble_max_duration_ms = 2000;
        constexpr f32 low_start_sensitivity_limit = 140.0;
        constexpr f32 low_width_sensitivity_limit = 400.0;
        constexpr f32 high_start_sensitivity_limit = 200.0;
        constexpr f32 high_width_sensitivity_limit = 700.0;
        // Try to provide some feeling of the frequency by reducing the amplitude depending on it.
        f32 low_frequency_scale = 1.0;
        if (vibration.low_frequency > low_start_sensitivity_limit)
        {
            low_frequency_scale =
                std::max(1.0f - (vibration.low_frequency - low_start_sensitivity_limit) /
                                    low_width_sensitivity_limit,
                         0.3f);
        }
        f32 low_amplitude = vibration.low_amplitude * low_frequency_scale;

        f32 high_frequency_scale = 1.0;
        if (vibration.high_frequency > high_start_sensitivity_limit)
        {
            high_frequency_scale =
                std::max(1.0f - (vibration.high_frequency - high_start_sensitivity_limit) /
                                    high_width_sensitivity_limit,
                         0.3f);
        }
        f32 high_amplitude = vibration.high_amplitude * high_frequency_scale;

        if (sdl_controller)
        {
            return SDL_RumbleGamepad(sdl_controller.get(), static_cast<u16>(low_amplitude),
                                     static_cast<u16>(high_amplitude), rumble_max_duration_ms);
        }
        else if (sdl_joystick)
        {
            return SDL_RumbleJoystick(sdl_joystick.get(), static_cast<u16>(low_amplitude),
                                      static_cast<u16>(high_amplitude), rumble_max_duration_ms);
        }

        return false;
    }

    bool HasHDRumble() const
    {
        if (sdl_controller)
        {
            const auto type = SDL_GetGamepadType(sdl_controller.get());
            return (type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO) ||
                   (type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT) ||
                   (type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT) ||
                   (type == SDL_GAMEPAD_TYPE_PS5);
        }
        return false;
    }

    void EnableVibration(bool is_enabled)
    {
        has_vibration = is_enabled;
        is_vibration_tested = true;
    }

    bool HasVibration() const
    {
        return has_vibration;
    }

    bool IsVibrationTested() const
    {
        return is_vibration_tested;
    }

    /**
     * The Pad identifier of the joystick
     */
    const PadIdentifier GetPadIdentifier() const
    {
        return {
            .guid = guid,
            .port = static_cast<std::size_t>(port),
            .pad = 0,
        };
    }

    /**
     * The guid of the joystick
     */
    const Common::UUID & GetGUID() const
    {
        return guid;
    }

    /**
     * The number of joystick from the same type that were connected before this joystick
     */
    int GetPort() const
    {
        return port;
    }

    SDL_Joystick * GetSDLJoystick() const
    {
        return sdl_joystick.get();
    }

    SDL_Gamepad * GetSDLGameController() const
    {
        return sdl_controller.get();
    }

    void SetSDLJoystick(SDL_Joystick * joystick, SDL_Gamepad * controller)
    {
        sdl_joystick.reset(joystick);
        sdl_controller.reset(controller);
    }

    bool IsJoyconLeft() const
    {
        const std::string controller_name = GetControllerName();
        if (std::strstr(controller_name.c_str(), "Joy-Con Left") != nullptr)
        {
            return true;
        }
        if (std::strstr(controller_name.c_str(), "Joy-Con (L)") != nullptr)
        {
            return true;
        }
        return false;
    }

    bool IsJoyconRight() const
    {
        const std::string controller_name = GetControllerName();
        if (std::strstr(controller_name.c_str(), "Joy-Con Right") != nullptr)
        {
            return true;
        }
        if (std::strstr(controller_name.c_str(), "Joy-Con (R)") != nullptr)
        {
            return true;
        }
        return false;
    }

    Common::Input::BatteryLevel GetBatteryLevel(SDL_PowerState state, int percent)
    {
        switch (state)
        {
        case SDL_POWERSTATE_ON_BATTERY:
            // The thresholds of the power levels SDL 2 reported
            if (percent < 0)
            {
                return Common::Input::BatteryLevel::None;
            }
            if (percent <= 5)
            {
                return Common::Input::BatteryLevel::Empty;
            }
            if (percent <= 20)
            {
                return Common::Input::BatteryLevel::Low;
            }
            if (percent <= 70)
            {
                return Common::Input::BatteryLevel::Medium;
            }
            return Common::Input::BatteryLevel::Full;
        case SDL_POWERSTATE_NO_BATTERY:
        case SDL_POWERSTATE_CHARGING:
        case SDL_POWERSTATE_CHARGED:
            return Common::Input::BatteryLevel::Charging;
        default:
            return Common::Input::BatteryLevel::None;
        }
    }

    std::string GetControllerName() const
    {
        if (sdl_controller)
        {
            switch (SDL_GetGamepadType(sdl_controller.get()))
            {
            case SDL_GAMEPAD_TYPE_XBOX360:
                return "Xbox 360 Controller";
            case SDL_GAMEPAD_TYPE_XBOXONE:
                return "Xbox One Controller";
            case SDL_GAMEPAD_TYPE_PS3:
                return "DualShock 3 Controller";
            case SDL_GAMEPAD_TYPE_PS4:
                return "DualShock 4 Controller";
            case SDL_GAMEPAD_TYPE_PS5:
                return "DualSense Controller";
            default:
                break;
            }
            const auto name = SDL_GetGamepadName(sdl_controller.get());
            if (name)
            {
                return name;
            }
        }

        if (sdl_joystick)
        {
            const auto name = SDL_GetJoystickName(sdl_joystick.get());
            if (name)
            {
                return name;
            }
        }

        return "Unknown";
    }

private:
    Common::UUID guid;
    int port;
    std::unique_ptr<SDL_Joystick, decltype(&SDL_CloseJoystick)> sdl_joystick;
    std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)> sdl_controller;
    mutable std::mutex mutex;

    u64 last_motion_update{};
    std::size_t motion_error_count{};
    bool has_gyro{false};
    bool has_accel{false};
    bool has_vibration{false};
    bool is_vibration_tested{false};
    BasicMotion motion;
};

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGUID(const Common::UUID & guid, int port)
{
    std::scoped_lock lock{joystick_map_mutex};
    const auto it = joystick_map.find(guid);

    if (it != joystick_map.end())
    {
        while (it->second.size() <= static_cast<std::size_t>(port))
        {
            auto joystick = std::make_shared<SDLJoystick>(guid, static_cast<int>(it->second.size()),
                                                          nullptr, nullptr);
            it->second.emplace_back(std::move(joystick));
        }

        return it->second[static_cast<std::size_t>(port)];
    }

    auto joystick = std::make_shared<SDLJoystick>(guid, 0, nullptr, nullptr);

    return joystick_map[guid].emplace_back(std::move(joystick));
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGUID(const std::string & guid, int port)
{
    return GetSDLJoystickByGUID(Common::UUID{guid}, port);
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickBySDLID(SDL_JoystickID sdl_id)
{
    auto sdl_joystick = SDL_GetJoystickFromID(sdl_id);
    const auto guid = GetGUID(sdl_joystick);

    std::scoped_lock lock{joystick_map_mutex};
    const auto map_it = joystick_map.find(guid);

    if (map_it == joystick_map.end())
    {
        return nullptr;
    }

    const auto vec_it = std::find_if(map_it->second.begin(), map_it->second.end(),
                                     [&sdl_joystick](const auto & joystick) {
                                         return joystick->GetSDLJoystick() == sdl_joystick;
                                     });

    if (vec_it == map_it->second.end())
    {
        return nullptr;
    }

    return *vec_it;
}

void SDLDriver::InitJoystick(SDL_JoystickID instance_id)
{
    if (SDL_GetJoystickFromID(instance_id) != nullptr)
    {
        // Already open: listed at start-up and announced again by an added event
        return;
    }
    SDL_Joystick * sdl_joystick = SDL_OpenJoystick(instance_id);
    SDL_Gamepad * sdl_gamecontroller = nullptr;

    if (!sdl_joystick)
    {
        LOG_ERROR(Input, "Failed to open joystick {}", instance_id);
        return;
    }

    if (SDL_IsGamepad(instance_id))
    {
        sdl_gamecontroller = SDL_OpenGamepad(instance_id);
    }

    const auto guid = GetGUID(sdl_joystick);

    if (inputSettings.enable_joycon_driver)
    {
        if (guid.uuid[5] == 0x05 && guid.uuid[4] == 0x7e &&
            (guid.uuid[8] == 0x06 || guid.uuid[8] == 0x07))
        {
            LOG_WARNING(Input, "Preferring joycon driver for device {}", instance_id);
            SDL_CloseGamepad(sdl_gamecontroller);
            SDL_CloseJoystick(sdl_joystick);
            return;
        }
    }

    if (inputSettings.enable_procon_driver)
    {
        if (guid.uuid[5] == 0x05 && guid.uuid[4] == 0x7e && guid.uuid[8] == 0x09)
        {
            LOG_WARNING(Input, "Preferring joycon driver for device {}", instance_id);
            SDL_CloseGamepad(sdl_gamecontroller);
            SDL_CloseJoystick(sdl_joystick);
            return;
        }
    }

    std::scoped_lock lock{joystick_map_mutex};
    if (joystick_map.find(guid) == joystick_map.end())
    {
        auto joystick = std::make_shared<SDLJoystick>(guid, 0, sdl_joystick, sdl_gamecontroller);
        PreSetController(joystick->GetPadIdentifier());
        joystick->EnableMotion();
        joystick_map[guid].emplace_back(std::move(joystick));
        return;
    }

    auto & joystick_guid_list = joystick_map[guid];
    const auto joystick_it =
        std::find_if(joystick_guid_list.begin(), joystick_guid_list.end(),
                     [](const auto & joystick) { return !joystick->GetSDLJoystick(); });

    if (joystick_it != joystick_guid_list.end())
    {
        (*joystick_it)->SetSDLJoystick(sdl_joystick, sdl_gamecontroller);
        (*joystick_it)->EnableMotion();
        return;
    }

    const int port = static_cast<int>(joystick_guid_list.size());
    auto joystick = std::make_shared<SDLJoystick>(guid, port, sdl_joystick, sdl_gamecontroller);
    PreSetController(joystick->GetPadIdentifier());
    joystick->EnableMotion();
    joystick_guid_list.emplace_back(std::move(joystick));
}

void SDLDriver::CloseJoystick(SDL_Joystick * sdl_joystick)
{
    if (sdl_joystick == nullptr)
    {
        return;
    }
    const auto guid = GetGUID(sdl_joystick);

    std::scoped_lock lock{joystick_map_mutex};
    // This call to guid is safe since the joystick is guaranteed to be in the map
    const auto & joystick_guid_list = joystick_map[guid];
    const auto joystick_it = std::find_if(joystick_guid_list.begin(), joystick_guid_list.end(),
                                          [&sdl_joystick](const auto & joystick) {
                                              return joystick->GetSDLJoystick() == sdl_joystick;
                                          });

    if (joystick_it != joystick_guid_list.end())
    {
        (*joystick_it)->SetSDLJoystick(nullptr, nullptr);
    }
}

void SDLDriver::PumpEvents() const
{
    if (initialized)
    {
#ifdef __APPLE__
        // The frontend owns the Cocoa event loop; this backend only needs controller
        // events. Do not let SDL pump native window events in a host frontend.
        SDL_UpdateJoysticks();
#else
        SDL_PumpEvents();
#endif
        // The event watcher already delivered these inputs. Keep motion events
        // from accumulating in SDL's queue during long sessions.
        SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_GAMEPAD_SENSOR_UPDATE);
    }
}

void SDLDriver::HandleGameControllerEvent(const SDL_Event & event)
{
    switch (event.type)
    {
    case SDL_EVENT_JOYSTICK_BUTTON_UP:
    {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jbutton.which))
        {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetButton(identifier, event.jbutton.button, false);
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
    {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jbutton.which))
        {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetButton(identifier, event.jbutton.button, true);
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_HAT_MOTION:
    {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jhat.which))
        {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetHatButton(identifier, event.jhat.hat, event.jhat.value);
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_AXIS_MOTION:
    {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jaxis.which))
        {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetAxis(identifier, event.jaxis.axis, event.jaxis.value / 32767.0f);
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
    {
        if (auto joystick = GetSDLJoystickBySDLID(event.gsensor.which))
        {
            if (joystick->UpdateMotion(event.gsensor))
            {
                const PadIdentifier identifier = joystick->GetPadIdentifier();
                SetMotion(identifier, 0, joystick->GetMotion());
            }
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_BATTERY_UPDATED:
    {
        if (auto joystick = GetSDLJoystickBySDLID(event.jbattery.which))
        {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetBattery(identifier,
                       joystick->GetBatteryLevel(event.jbattery.state, event.jbattery.percent));
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_REMOVED:
        LOG_DEBUG(Input, "Controller removed with Instance_ID {}", event.jdevice.which);
        CloseJoystick(SDL_GetJoystickFromID(event.jdevice.which));
        break;
    case SDL_EVENT_JOYSTICK_ADDED:
        LOG_DEBUG(Input, "Controller connected with Instance_ID {}", event.jdevice.which);
        InitJoystick(event.jdevice.which);
        break;
    }
}

void SDLDriver::CloseJoysticks()
{
    std::scoped_lock lock{joystick_map_mutex};
    joystick_map.clear();
}

SDLDriver::SDLDriver(std::string input_engine_) :
    InputEngine(std::move(input_engine_))
{
    // Set our application name. Currently passed to DBus by SDL and visible to the user through
    // their desktop environment.
    SDL_SetHint(SDL_HINT_APP_NAME, "NxEmu");

    if (!inputSettings.enable_raw_input)
    {
        // Disable raw input. When enabled this setting causes SDL to die when a web applet opens
        SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    }

    // Enable enhanced reports. This prevents SDL from disabling motion on PS4 and PS5 controllers
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    // Disable hidapi drivers for joycon controllers when the custom joycon driver is enabled
    if (inputSettings.enable_joycon_driver)
    {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "0");
    }
    else
    {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOYCON_HOME_LED, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_COMBINE_JOY_CONS, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_VERTICAL_JOY_CONS, "1");
    }

    // Disable hidapi drivers for pro controllers when the custom joycon driver is enabled
    if (inputSettings.enable_procon_driver)
    {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "0");
    }
    else
    {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH_HOME_LED, "0");
    }

    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH_PLAYER_LED, "1");
    // Gamepad buttons are positional, so Nintendo and other controllers share one button mapping

    // Windows and Linux have native Xbox backends. macOS needs HIDAPI for
    // supported USB Xbox controllers, so retain SDL's platform default there.
#ifndef __APPLE__
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");
#endif

    // If the frontend is going to manage the event loop, then we don't start one here
    start_thread = SDL_WasInit(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD) == 0;
    if (start_thread && !SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD))
    {
        LOG_CRITICAL(Input, "SDL_Init failed with: {}", SDL_GetError());
        return;
    }

    SDL_AddEventWatch(&SDLEventWatcher, this);

    initialized = true;
    if (start_thread)
    {
        vibration_thread = std::thread([this] {
            Common::SetCurrentThreadName("SDL_Vibration");
            using namespace std::chrono_literals;
            while (initialized)
            {
                SendVibrations();
                std::this_thread::sleep_for(10ms);
            }
        });
    }
    // Because the events for joystick connection happens before we have our event watcher added, we
    // can just open all the joysticks right here
    int count = 0;
    if (SDL_JoystickID * joysticks = SDL_GetJoysticks(&count))
    {
        for (int i = 0; i < count; ++i)
        {
            InitJoystick(joysticks[i]);
        }
        SDL_free(joysticks);
    }
}

SDLDriver::~SDLDriver()
{
    CloseJoysticks();
    SDL_RemoveEventWatch(&SDLEventWatcher, this);

    initialized = false;
    if (start_thread)
    {
        if (vibration_thread.joinable())
        {
            vibration_thread.join();
        }
        SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    }
}

std::vector<Common::ParamPackage> SDLDriver::GetInputDevices() const
{
    std::vector<Common::ParamPackage> devices;
    std::unordered_map<int, std::shared_ptr<SDLJoystick>> joycon_pairs;
    for (const auto & [key, value] : joystick_map)
    {
        for (const auto & joystick : value)
        {
            if (!joystick->GetSDLJoystick())
            {
                continue;
            }
            const std::string name =
                fmt::format("{} {}", joystick->GetControllerName(), joystick->GetPort());
            devices.emplace_back(Common::ParamPackage{
                {"engine", GetEngineName()},
                {"display", std::move(name)},
                {"guid", joystick->GetGUID().RawString()},
                {"port", std::to_string(joystick->GetPort())},
            });
            if (joystick->IsJoyconLeft())
            {
                joycon_pairs.insert_or_assign(joystick->GetPort(), joystick);
            }
        }
    }

    // Add dual controllers
    for (const auto & [key, value] : joystick_map)
    {
        for (const auto & joystick : value)
        {
            if (joystick->IsJoyconRight())
            {
                if (!joycon_pairs.contains(joystick->GetPort()))
                {
                    continue;
                }
                const auto joystick2 = joycon_pairs.at(joystick->GetPort());

                const std::string name =
                    fmt::format("{} {}", "Nintendo Dual Joy-Con", joystick->GetPort());
                devices.emplace_back(Common::ParamPackage{
                    {"engine", GetEngineName()},
                    {"display", std::move(name)},
                    {"guid", joystick->GetGUID().RawString()},
                    {"guid2", joystick2->GetGUID().RawString()},
                    {"port", std::to_string(joystick->GetPort())},
                });
            }
        }
    }
    return devices;
}

Common::Input::DriverResult SDLDriver::SetVibration(
    const PadIdentifier & identifier, const Common::Input::VibrationStatus & vibration)
{
    const auto joystick =
        GetSDLJoystickByGUID(identifier.guid.RawString(), static_cast<int>(identifier.port));
    const auto process_amplitude_exp = [](f32 amplitude, f32 factor) {
        return (amplitude + std::pow(amplitude, factor)) * 0.5f * 0xFFFF;
    };

    // Default exponential curve for rumble
    f32 factor = 0.35f;

    // If vibration is set as a linear output use a flatter value
    if (vibration.type == Common::Input::VibrationAmplificationType::Linear)
    {
        factor = 0.5f;
    }

    // Amplitude for HD rumble needs no modification
    if (joystick->HasHDRumble())
    {
        factor = 1.0f;
    }

    const Common::Input::VibrationStatus new_vibration{
        .low_amplitude = process_amplitude_exp(vibration.low_amplitude, factor),
        .low_frequency = vibration.low_frequency,
        .high_amplitude = process_amplitude_exp(vibration.high_amplitude, factor),
        .high_frequency = vibration.high_frequency,
        .type = Common::Input::VibrationAmplificationType::Exponential,
    };

    vibration_queue.Push(VibrationRequest{
        .identifier = identifier,
        .vibration = new_vibration,
    });

    return Common::Input::DriverResult::Success;
}

bool SDLDriver::IsVibrationEnabled(const PadIdentifier & identifier)
{
    const auto joystick =
        GetSDLJoystickByGUID(identifier.guid.RawString(), static_cast<int>(identifier.port));

    static constexpr Common::Input::VibrationStatus test_vibration{
        .low_amplitude = 1,
        .low_frequency = 160.0f,
        .high_amplitude = 1,
        .high_frequency = 320.0f,
        .type = Common::Input::VibrationAmplificationType::Exponential,
    };

    static constexpr Common::Input::VibrationStatus zero_vibration{
        .low_amplitude = 0,
        .low_frequency = 160.0f,
        .high_amplitude = 0,
        .high_frequency = 320.0f,
        .type = Common::Input::VibrationAmplificationType::Exponential,
    };

    if (joystick->IsVibrationTested())
    {
        return joystick->HasVibration();
    }

    // First vibration might fail
    joystick->RumblePlay(test_vibration);

    // Wait for about 15ms to ensure the controller is ready for the stop command
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    if (!joystick->RumblePlay(zero_vibration))
    {
        joystick->EnableVibration(false);
        return false;
    }

    joystick->EnableVibration(true);
    return true;
}

void SDLDriver::SendVibrations()
{
    std::vector<VibrationRequest> filtered_vibrations{};
    while (!vibration_queue.Empty())
    {
        VibrationRequest request;
        vibration_queue.Pop(request);
        const auto joystick = GetSDLJoystickByGUID(request.identifier.guid.RawString(),
                                                   static_cast<int>(request.identifier.port));
        const auto it = std::find_if(filtered_vibrations.begin(), filtered_vibrations.end(),
                                     [request](VibrationRequest vibration) {
                                         return vibration.identifier == request.identifier;
                                     });
        if (it == filtered_vibrations.end())
        {
            filtered_vibrations.push_back(std::move(request));
            continue;
        }
        *it = request;
    }

    for (const auto & vibration : filtered_vibrations)
    {
        const auto joystick = GetSDLJoystickByGUID(vibration.identifier.guid.RawString(),
                                                   static_cast<int>(vibration.identifier.port));
        joystick->RumblePlay(vibration.vibration);
    }
}

Common::ParamPackage SDLDriver::BuildAnalogParamPackageForButton(int port, const Common::UUID & guid,
                                                                 s32 axis, float value) const
{
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("axis", axis);
    params.Set("threshold", "0.5");
    params.Set("invert", value < 0 ? "-" : "+");
    return params;
}

Common::ParamPackage SDLDriver::BuildButtonParamPackageForButton(int port, const Common::UUID & guid,
                                                                 s32 button) const
{
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("button", button);
    return params;
}

Common::ParamPackage SDLDriver::BuildHatParamPackageForButton(int port, const Common::UUID & guid,
                                                              s32 hat, u8 value) const
{
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("hat", hat);
    params.Set("direction", GetHatButtonName(value));
    return params;
}

Common::ParamPackage SDLDriver::BuildMotionParam(int port, const Common::UUID & guid) const
{
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("motion", 0);
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    return params;
}

Common::ParamPackage SDLDriver::BuildParamPackageForBinding(
    int port, const Common::UUID & guid, const SDL_GamepadBinding & binding) const
{
    switch (binding.input_type)
    {
    case SDL_GAMEPAD_BINDTYPE_NONE:
        break;
    case SDL_GAMEPAD_BINDTYPE_AXIS:
        return BuildAnalogParamPackageForButton(port, guid, binding.input.axis.axis);
    case SDL_GAMEPAD_BINDTYPE_BUTTON:
        return BuildButtonParamPackageForButton(port, guid, binding.input.button);
    case SDL_GAMEPAD_BINDTYPE_HAT:
        return BuildHatParamPackageForButton(port, guid, binding.input.hat.hat,
                                             static_cast<u8>(binding.input.hat.hat_mask));
    }
    return {};
}

Common::ParamPackage SDLDriver::BuildParamPackageForAnalog(PadIdentifier identifier, int axis_x,
                                                           int axis_y, float offset_x,
                                                           float offset_y) const
{
    Common::ParamPackage params;
    params.Set("engine", GetEngineName());
    params.Set("port", static_cast<int>(identifier.port));
    params.Set("guid", identifier.guid.RawString());
    params.Set("axis_x", axis_x);
    params.Set("axis_y", axis_y);
    params.Set("offset_x", offset_x);
    params.Set("offset_y", offset_y);
    params.Set("invert_x", "+");
    params.Set("invert_y", "+");
    return params;
}

ButtonMapping SDLDriver::GetButtonMappingForDevice(const IParamPackage & params)
{
    if (!params.Has("guid") || !params.Has("port"))
    {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.GetString("guid", ""), params.GetInt("port", 0));

    auto * controller = joystick->GetSDLGameController();
    if (controller == nullptr)
    {
        return {};
    }

    // This list is missing ZL/ZR since those are not considered buttons in SDL GameController.
    // We will add those afterwards
    ButtonBindings switch_to_sdl_button;

    switch_to_sdl_button = GetDefaultButtonBinding(joystick);

    // Add the missing bindings for ZL/ZR
    static constexpr ZButtonBindings switch_to_sdl_axis{{
        {NativeButtonValues::ZL, SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
        {NativeButtonValues::ZR, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    }};

    // Parameters contain two joysticks return dual
    if (params.Has("guid2"))
    {
        const auto joystick2 = GetSDLJoystickByGUID(params.GetString("guid2", ""), params.GetInt("port", 0));

        if (joystick2->GetSDLGameController() != nullptr)
        {
            return GetDualControllerMapping(joystick, joystick2, switch_to_sdl_button,
                                            switch_to_sdl_axis);
        }
    }

    return GetSingleControllerMapping(joystick, switch_to_sdl_button, switch_to_sdl_axis);
}

ButtonBindings SDLDriver::GetDefaultButtonBinding(
    const std::shared_ptr<SDLJoystick> & joystick) const
{
    // Default SL/SR mapping for other controllers
    auto sll_button = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    auto srl_button = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
    auto slr_button = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    auto srr_button = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;

    if (joystick->IsJoyconLeft())
    {
        sll_button = SDL_GAMEPAD_BUTTON_LEFT_PADDLE1;
        srl_button = SDL_GAMEPAD_BUTTON_LEFT_PADDLE2;
    }
    if (joystick->IsJoyconRight())
    {
        slr_button = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2;
        srr_button = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1;
    }

    return {
        std::pair{NativeButtonValues::A, SDL_GAMEPAD_BUTTON_EAST},
        {NativeButtonValues::B, SDL_GAMEPAD_BUTTON_SOUTH},
        {NativeButtonValues::X, SDL_GAMEPAD_BUTTON_NORTH},
        {NativeButtonValues::Y, SDL_GAMEPAD_BUTTON_WEST},
        {NativeButtonValues::LStick, SDL_GAMEPAD_BUTTON_LEFT_STICK},
        {NativeButtonValues::RStick, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
        {NativeButtonValues::L, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
        {NativeButtonValues::R, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {NativeButtonValues::Plus, SDL_GAMEPAD_BUTTON_START},
        {NativeButtonValues::Minus, SDL_GAMEPAD_BUTTON_BACK},
        {NativeButtonValues::DLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
        {NativeButtonValues::DUp, SDL_GAMEPAD_BUTTON_DPAD_UP},
        {NativeButtonValues::DRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {NativeButtonValues::DDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {NativeButtonValues::SLLeft, sll_button},
        {NativeButtonValues::SRLeft, srl_button},
        {NativeButtonValues::SLRight, slr_button},
        {NativeButtonValues::SRRight, srr_button},
        {NativeButtonValues::Home, SDL_GAMEPAD_BUTTON_GUIDE},
        {NativeButtonValues::Screenshot, SDL_GAMEPAD_BUTTON_MISC1},
    };
}

ButtonMapping SDLDriver::GetSingleControllerMapping(
    const std::shared_ptr<SDLJoystick> & joystick, const ButtonBindings & switch_to_sdl_button,
    const ZButtonBindings & switch_to_sdl_axis) const
{
    ButtonMapping mapping;
    mapping.reserve(switch_to_sdl_button.size() + switch_to_sdl_axis.size());
    auto * controller = joystick->GetSDLGameController();

    for (const auto & [switch_button, sdl_button] : switch_to_sdl_button)
    {
        const auto binding = GetBindForButton(controller, sdl_button);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto & [switch_button, sdl_axis] : switch_to_sdl_axis)
    {
        const auto binding = GetBindForAxis(controller, sdl_axis);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }

    return mapping;
}

ButtonMapping SDLDriver::GetDualControllerMapping(const std::shared_ptr<SDLJoystick> & joystick,
                                                  const std::shared_ptr<SDLJoystick> & joystick2,
                                                  const ButtonBindings & switch_to_sdl_button,
                                                  const ZButtonBindings & switch_to_sdl_axis) const
{
    ButtonMapping mapping;
    mapping.reserve(switch_to_sdl_button.size() + switch_to_sdl_axis.size());
    auto * controller = joystick->GetSDLGameController();
    auto * controller2 = joystick2->GetSDLGameController();

    for (const auto & [switch_button, sdl_button] : switch_to_sdl_button)
    {
        if (IsButtonOnLeftSide(switch_button))
        {
            const auto binding = GetBindForButton(controller2, sdl_button);
            mapping.insert_or_assign(
                switch_button,
                BuildParamPackageForBinding(joystick2->GetPort(), joystick2->GetGUID(), binding));
            continue;
        }
        const auto binding = GetBindForButton(controller, sdl_button);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto & [switch_button, sdl_axis] : switch_to_sdl_axis)
    {
        if (IsButtonOnLeftSide(switch_button))
        {
            const auto binding = GetBindForAxis(controller2, sdl_axis);
            mapping.insert_or_assign(
                switch_button,
                BuildParamPackageForBinding(joystick2->GetPort(), joystick2->GetGUID(), binding));
            continue;
        }
        const auto binding = GetBindForAxis(controller, sdl_axis);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }

    return mapping;
}

bool SDLDriver::IsButtonOnLeftSide(NativeButtonValues button) const
{
    switch (button)
    {
    case NativeButtonValues::DDown:
    case NativeButtonValues::DLeft:
    case NativeButtonValues::DRight:
    case NativeButtonValues::DUp:
    case NativeButtonValues::L:
    case NativeButtonValues::LStick:
    case NativeButtonValues::Minus:
    case NativeButtonValues::Screenshot:
    case NativeButtonValues::ZL:
        return true;
    default:
        return false;
    }
}

AnalogMapping SDLDriver::GetAnalogMappingForDevice(const IParamPackage & params)
{
    if (!params.Has("guid") || !params.Has("port"))
    {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.GetString("guid", ""), params.GetInt("port", 0));
    const auto joystick2 = GetSDLJoystickByGUID(params.GetString("guid2", ""), params.GetInt("port", 0));
    auto * controller = joystick->GetSDLGameController();
    if (controller == nullptr)
    {
        return {};
    }

    AnalogMapping mapping = {};
    const auto binding_left_x =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_LEFTX);
    const auto binding_left_y =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_LEFTY);
    if (params.Has("guid2"))
    {
        const auto identifier = joystick2->GetPadIdentifier();
        PreSetController(identifier);
        PreSetAxis(identifier, binding_left_x.input.axis.axis);
        PreSetAxis(identifier, binding_left_y.input.axis.axis);
        const auto left_offset_x = -GetAxis(identifier, binding_left_x.input.axis.axis);
        const auto left_offset_y = GetAxis(identifier, binding_left_y.input.axis.axis);
        mapping.insert_or_assign(NativeAnalogValues::LStick, BuildParamPackageForAnalog(identifier, binding_left_x.input.axis.axis, binding_left_y.input.axis.axis, left_offset_x, left_offset_y));
    }
    else
    {
        const auto identifier = joystick->GetPadIdentifier();
        PreSetController(identifier);
        PreSetAxis(identifier, binding_left_x.input.axis.axis);
        PreSetAxis(identifier, binding_left_y.input.axis.axis);
        const auto left_offset_x = -GetAxis(identifier, binding_left_x.input.axis.axis);
        const auto left_offset_y = GetAxis(identifier, binding_left_y.input.axis.axis);
        mapping.insert_or_assign(NativeAnalogValues::LStick, BuildParamPackageForAnalog(identifier, binding_left_x.input.axis.axis, binding_left_y.input.axis.axis, left_offset_x, left_offset_y));
    }
    const auto binding_right_x =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_RIGHTX);
    const auto binding_right_y =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_RIGHTY);
    const auto identifier = joystick->GetPadIdentifier();
    PreSetController(identifier);
    PreSetAxis(identifier, binding_right_x.input.axis.axis);
    PreSetAxis(identifier, binding_right_y.input.axis.axis);
    const auto right_offset_x = -GetAxis(identifier, binding_right_x.input.axis.axis);
    const auto right_offset_y = GetAxis(identifier, binding_right_y.input.axis.axis);
    mapping.insert_or_assign(NativeAnalogValues::RStick,
                             BuildParamPackageForAnalog(identifier, binding_right_x.input.axis.axis,
                                                        binding_right_y.input.axis.axis, right_offset_x,
                                                        right_offset_y));
    return mapping;
}

MotionMapping SDLDriver::GetMotionMappingForDevice(const IParamPackage & params)
{
    if (!params.Has("guid") || !params.Has("port"))
    {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.GetString("guid", ""), params.GetInt("port", 0));
    const auto joystick2 = GetSDLJoystickByGUID(params.GetString("guid2", ""), params.GetInt("port", 0));
    auto * controller = joystick->GetSDLGameController();
    if (controller == nullptr)
    {
        return {};
    }

    MotionMapping mapping = {};
    joystick->EnableMotion();

    if (joystick->HasMotion())
    {
        mapping.insert_or_assign(NativeMotionValues::MotionRight,
                                 BuildMotionParam(joystick->GetPort(), joystick->GetGUID()));
    }
    if (params.Has("guid2"))
    {
        joystick2->EnableMotion();
        if (joystick2->HasMotion())
        {
            mapping.insert_or_assign(NativeMotionValues::MotionLeft,
                                     BuildMotionParam(joystick2->GetPort(), joystick2->GetGUID()));
        }
    }
    else
    {
        if (joystick->HasMotion())
        {
            mapping.insert_or_assign(NativeMotionValues::MotionLeft,
                                     BuildMotionParam(joystick->GetPort(), joystick->GetGUID()));
        }
    }

    return mapping;
}

ButtonNames SDLDriver::GetUIName(const IParamPackage & params) const
{
    if (params.Has("button"))
    {
        // TODO(German77): Find how to substitute the values for real button names
        return ButtonNames::Value;
    }
    if (params.Has("hat"))
    {
        return ButtonNames::Value;
    }
    if (params.Has("axis"))
    {
        return ButtonNames::Value;
    }
    if (params.Has("axis_x") && params.Has("axis_y") && params.Has("axis_z"))
    {
        return ButtonNames::Value;
    }
    if (params.Has("motion"))
    {
        return ButtonNames::Engine;
    }

    return ButtonNames::Invalid;
}

std::string SDLDriver::GetHatButtonName(u8 direction_value) const
{
    switch (direction_value)
    {
    case SDL_HAT_UP:
        return "up";
    case SDL_HAT_DOWN:
        return "down";
    case SDL_HAT_LEFT:
        return "left";
    case SDL_HAT_RIGHT:
        return "right";
    default:
        return {};
    }
}

u8 SDLDriver::GetHatButtonId(const std::string & direction_name) const
{
    Uint8 direction;
    if (direction_name == "up")
    {
        direction = SDL_HAT_UP;
    }
    else if (direction_name == "down")
    {
        direction = SDL_HAT_DOWN;
    }
    else if (direction_name == "left")
    {
        direction = SDL_HAT_LEFT;
    }
    else if (direction_name == "right")
    {
        direction = SDL_HAT_RIGHT;
    }
    else
    {
        direction = 0;
    }
    return direction;
}

bool SDLDriver::IsStickInverted(const IParamPackage & params)
{
    if (!params.Has("guid") || !params.Has("port"))
    {
        return false;
    }
    const auto joystick = GetSDLJoystickByGUID(params.GetString("guid", ""), params.GetInt("port", 0));
    if (joystick == nullptr)
    {
        return false;
    }
    auto * controller = joystick->GetSDLGameController();
    if (controller == nullptr)
    {
        return false;
    }

    const auto & axis_x = params.GetInt("axis_x", 0);
    const auto & axis_y = params.GetInt("axis_y", 0);
    const auto binding_left_x =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_LEFTX);
    const auto binding_right_x =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_RIGHTX);
    const auto binding_left_y =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_LEFTY);
    const auto binding_right_y =
        GetBindForAxis(controller, SDL_GAMEPAD_AXIS_RIGHTY);

    if (axis_x != binding_left_y.input.axis.axis && axis_x != binding_right_y.input.axis.axis)
    {
        return false;
    }
    if (axis_y != binding_left_x.input.axis.axis && axis_y != binding_right_x.input.axis.axis)
    {
        return false;
    }
    return true;
}

} // namespace InputCommon
