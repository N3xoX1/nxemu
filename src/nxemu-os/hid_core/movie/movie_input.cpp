// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "hid_core/movie/movie_input.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <utility>

#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/touch_screen/touch_types.h"
#include "os_settings.h"

namespace Core::HID::Movie
{
namespace
{
constexpr std::array<float, 2> TouchSize{static_cast<float>(Service::HID::TouchSensorWidth), static_cast<float>(Service::HID::TouchSensorHeight)};

static_assert(offsetof(ControllerMotion, atRest) == sizeof(ControllerMotionSample::block));
static_assert(offsetof(InputConsoleMotion, is_at_rest) == sizeof(ConsoleMotionSample::block));

void SetBit(uint64_t & buttons, uint64_t bit, bool pressed)
{
    buttons = pressed ? buttons | bit : buttons & ~bit;
}

void ToSample(const InputControllerState & state, PlayerSample & player)
{
    player.buttons = state.npad_buttons;
    SetBit(player.buttons, LeftTriggerPressed, state.left_trigger_pressed);
    SetBit(player.buttons, RightTriggerPressed, state.right_trigger_pressed);
    SetBit(player.buttons, HomePressed, state.home);
    SetBit(player.buttons, CapturePressed, state.capture);
    player.debug_buttons = state.debug_pad_buttons;
    player.left_stick = {state.left_stick.x, state.left_stick.y};
    player.right_stick = {state.right_stick.x, state.right_stick.y};
    player.triggers = {state.left_trigger, state.right_trigger};
    player.ring_force.values = {state.ring_force};
    for (std::size_t i = 0; i < player.motion.size(); i++)
    {
        std::memcpy(&player.motion[i].block, &state.motion[i], sizeof(player.motion[i].block));
        player.motion[i].at_rest = state.motion[i].atRest;
    }
}

void FromSample(const PlayerSample & player, InputControllerState & state)
{
    state.npad_buttons = player.buttons & ~(LeftTriggerPressed | RightTriggerPressed | HomePressed | CapturePressed);
    state.left_trigger_pressed = (player.buttons & LeftTriggerPressed) != 0;
    state.right_trigger_pressed = (player.buttons & RightTriggerPressed) != 0;
    state.home = (player.buttons & HomePressed) != 0;
    state.capture = (player.buttons & CapturePressed) != 0;
    state.debug_pad_buttons = player.debug_buttons;
    state.left_stick = {player.left_stick[0], player.left_stick[1]};
    state.right_stick = {player.right_stick[0], player.right_stick[1]};
    state.left_trigger = player.triggers[0];
    state.right_trigger = player.triggers[1];
    state.ring_force = player.ring_force.values[0];
    for (std::size_t i = 0; i < player.motion.size(); i++)
    {
        std::memcpy(&state.motion[i], &player.motion[i].block, sizeof(player.motion[i].block));
        state.motion[i].atRest = player.motion[i].at_rest;
    }
}

// The middle of the pixel, so that the way back gives the same pixel
float FromPixel(int32_t pixel, float size)
{
    return (static_cast<float>(pixel) + 0.5f) / size;
}
} // namespace

class MovieInput::PlayerInput final :
    public IInputController
{
public:
    PlayerInput(IInputController & input, const MovieSession & session, std::size_t player) :
        m_input(input),
        m_session(session),
        m_player(player)
    {
    }

    void GetState(InputControllerState & state) const override
    {
        m_input.GetState(state);
        m_session.WithSample([&](const InputSample & sample) { FromSample(sample.players[m_player], state); });
    }

    void GetPlayerConfig(InputPlayerConfig & config) const override
    {
        m_input.GetPlayerConfig(config);
        if (m_session.CurrentMode() == MovieSession::Mode::Playing)
        {
            m_session.WithSample([&](const InputSample & sample) {
                config.connected = sample.players[m_player].connected;
                config.controller_type = sample.players[m_player].type;
            });
        }
    }

    void RegisterCallback(ControllerEventCallback callback, void * user) override
    {
        m_callback = callback;
        m_user = user;
        m_input.RegisterCallback(OnEvent, this);
    }

    void UnregisterCallback(ControllerEventCallback /*callback*/, void * /*user*/) override
    {
        m_input.UnregisterCallback(OnEvent, this);
    }

    void StatusUpdate() override { m_input.StatusUpdate(); }
    uint32_t GetCameraData(uint64_t & sample, InputCameraFormat & format, uint8_t * data, uint32_t size) const override { return m_input.GetCameraData(sample, format, data, size); }
    void GetNfcStatus(InputNfcStatus & status) const override { m_input.GetNfcStatus(status); }
    bool SetVibration(InputDeviceIndex device, const InputVibration & vibration) override { return m_input.SetVibration(device, vibration); }
    bool IsVibrationEnabled(InputDeviceIndex device) const override { return m_input.IsVibrationEnabled(device); }
    InputDriverResult SetPollingMode(InputDeviceIndex device, InputPollingMode mode) override { return m_input.SetPollingMode(device, mode); }
    bool SetCameraFormat(InputCameraFormat format) override { return m_input.SetCameraFormat(format); }
    void SetLedPattern(bool led1, bool led2, bool led3, bool led4) override { m_input.SetLedPattern(led1, led2, led3, led4); }
    void SetGyroscopeZeroDriftMode(InputGyroscopeZeroDriftMode mode) override { m_input.SetGyroscopeZeroDriftMode(mode); }
    InputNfcState SupportsNfc() const override { return m_input.SupportsNfc(); }
    bool StartNfcPolling() override { return m_input.StartNfcPolling(); }
    bool StopNfcPolling() override { return m_input.StopNfcPolling(); }
    bool ReadAmiiboData(uint8_t * data, uint32_t size, uint32_t & read_size) override { return m_input.ReadAmiiboData(data, size, read_size); }
    bool WriteNfcData(const uint8_t * data, uint32_t size) override { return m_input.WriteNfcData(data, size); }
    bool ReadMifareData(const InputMifareRequest & request, InputMifareRequest & data) override { return m_input.ReadMifareData(request, data); }
    bool WriteMifareData(const InputMifareRequest & request) override { return m_input.WriteMifareData(request); }
    void SetPlayerConfig(const InputPlayerConfig & config) override { m_input.SetPlayerConfig(config); }
    void ReloadFromSettings() override { m_input.ReloadFromSettings(); }
    void SaveCurrentConfig() override { m_input.SaveCurrentConfig(); }

private:
    static void CALL OnEvent(ControllerTriggerType type, void * user)
    {
        const PlayerInput & player = *static_cast<PlayerInput *>(user);
        // A press on the real controller would connect it.
        if (type == ControllerTriggerType::Button && player.m_session.CurrentMode() == MovieSession::Mode::Playing)
        {
            return;
        }
        player.m_callback(type, player.m_user);
    }

    IInputController & m_input;
    const MovieSession & m_session;
    const std::size_t m_player;
    ControllerEventCallback m_callback = nullptr;
    void * m_user = nullptr;
};

MovieInput::MovieInput(IInput & input, HIDCore & hid_core) :
    m_input(input),
    m_hid_core(hid_core),
    m_session(*this)
{
    for (uint32_t i = 0; i < INPUT_MAX_PLAYERS; i++)
    {
        m_controllers[i] = std::make_unique<PlayerInput>(input.Controller(i), m_session, i);
    }
}

MovieInput::~MovieInput() = default;

void MovieInput::EndFrame(std::chrono::nanoseconds now, int32_t swap_interval)
{
    // Other values are not a number of refreshes (NormalizeSwapInterval).
    const uint32_t refreshes = swap_interval >= 1 && swap_interval < 5 ? static_cast<uint32_t>(swap_interval) : 1;
    if (!m_session.EndFrame(now, refreshes))
    {
        return;
    }
    // Now, not at the next update of the controllers: the game may read them right after this frame.
    std::scoped_lock lock{m_callback_mutex};
    if (m_new_sample_callback)
    {
        m_new_sample_callback();
    }
}

void MovieInput::SetNewSampleCallback(std::function<void()> callback)
{
    std::scoped_lock lock{m_callback_mutex};
    m_new_sample_callback = std::move(callback);
}

void MovieInput::Read(InputSample & sample) const
{
    for (uint32_t i = 0; i < INPUT_MAX_PLAYERS; i++)
    {
        InputControllerState state{};
        m_input.Controller(i).GetState(state);
        ToSample(state, sample.players[i]);
        const EmulatedController & controller = *m_hid_core.GetEmulatedControllerByIndex(i);
        sample.players[i].connected = controller.IsConnected();
        sample.players[i].type = EmulatedController::MapNPadToSettingsType(controller.GetNpadStyleIndex());
    }

    InputConsoleState console{};
    m_input.GetConsoleState(console);
    for (std::size_t i = 0; i < sample.touch.size(); i++)
    {
        const InputTouchFinger & finger = console.touch[i];
        TouchSample & touch = sample.touch[i];
        touch.pressed = finger.pressed;
        touch.id = finger.id;
        touch.position = {};
        if (finger.pressed)
        {
            touch.position = {static_cast<int32_t>(finger.x * TouchSize[0]), static_cast<int32_t>(finger.y * TouchSize[1])};
        }
    }
    std::memcpy(&sample.console_motion.block, &console.motion, sizeof(sample.console_motion.block));
    sample.console_motion.at_rest = console.motion.is_at_rest;

    InputKeyboardState keyboard{};
    m_input.GetKeyboardState(keyboard);
    std::copy_n(keyboard.keys, sample.keyboard.keys.size(), sample.keyboard.keys.begin());
    sample.keyboard.modifiers = keyboard.modifiers;
}

void MovieInput::Connect(const InputSample & from, const InputSample & to)
{
    for (std::size_t i = 0; i < to.players.size(); i++)
    {
        const PlayerSample & before = from.players[i];
        const PlayerSample & after = to.players[i];
        if (before.connected == after.connected && before.type == after.type)
        {
            continue;
        }
        EmulatedController & controller = *m_hid_core.GetEmulatedControllerByIndex(i);
        const NpadStyleIndex type = EmulatedController::MapSettingsTypeToNPad(after.type);
        if (!after.connected || controller.GetNpadStyleIndex() != type)
        {
            controller.Disconnect();
            controller.SetNpadStyleIndex(type);
        }
        if (after.connected)
        {
            controller.Connect();
        }
    }
}

bool MovieInput::IsDocked() const
{
    return osSettings.use_docked_mode == DockedMode::Docked;
}

uint16_t MovieInput::Version() const
{
    return m_input.Version();
}

void MovieInput::InitializeInput()
{
    m_input.InitializeInput();
}

void MovieInput::ReloadInputDevices()
{
    m_input.ReloadInputDevices();
}

IInputController & MovieInput::Controller(uint32_t player)
{
    return *m_controllers[player];
}

void MovieInput::GetConsoleState(InputConsoleState & state) const
{
    m_input.GetConsoleState(state);
    m_session.WithSample([&](const InputSample & sample) {
        for (std::size_t i = 0; i < sample.touch.size(); i++)
        {
            const TouchSample & touch = sample.touch[i];
            state.touch[i].pressed = touch.pressed;
            state.touch[i].id = touch.id;
            state.touch[i].x = FromPixel(touch.position[0], TouchSize[0]);
            state.touch[i].y = FromPixel(touch.position[1], TouchSize[1]);
        }
        std::memcpy(&state.motion, &sample.console_motion.block, sizeof(sample.console_motion.block));
        state.motion.is_at_rest = sample.console_motion.at_rest;
    });
}

void MovieInput::GetKeyboardState(InputKeyboardState & state) const
{
    m_input.GetKeyboardState(state);
    m_session.WithSample([&](const InputSample & sample) {
        std::ranges::copy(sample.keyboard.keys, state.keys);
        state.modifiers = sample.keyboard.modifiers;
    });
}

void MovieInput::GetMouseState(InputMouseState & state) const
{
    m_input.GetMouseState(state);
}

IInputHost & MovieInput::Host()
{
    return m_input.Host();
}

IInputConfig & MovieInput::Config()
{
    return m_input.Config();
}

IInputAndroid * MovieInput::Android()
{
    return m_input.Android();
}

} // namespace Core::HID::Movie
