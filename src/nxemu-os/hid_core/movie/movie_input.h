// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <functional>
#include <memory>
#include <mutex>

#include <nxemu-module-spec/input.h>

#include "hid_core/movie/movie_session.h"

namespace Core::HID
{
class HIDCore;
}

namespace Core::HID::Movie
{

// Stands between the input module and the emulated console. It passes everything on, and gives the
// sample of the movie while there is one. The interface of NXEmu uses the input module directly, so
// the player can still use the menus during a movie.
class MovieInput final :
    public IInput,
    private InputDevices
{
public:
    MovieInput(IInput & input, HIDCore & hid_core);
    ~MovieInput();

    MovieInput(const MovieInput &) = delete;
    MovieInput & operator=(const MovieInput &) = delete;

    MovieSession & Session() { return m_session; }

    // Called by the display service when the game has given it a frame
    void EndFrame(std::chrono::nanoseconds now, int32_t swap_interval);
    // The function brings the memory that the game reads up to date.
    void SetNewSampleCallback(std::function<void()> callback);

    // IInput
    uint16_t Version() const override;
    void InitializeInput() override;
    void ReloadInputDevices() override;
    IInputController & Controller(uint32_t player) override;
    void GetConsoleState(InputConsoleState & state) const override;
    void GetKeyboardState(InputKeyboardState & state) const override;
    void GetMouseState(InputMouseState & state) const override;
    IInputHost & Host() override;
    IInputConfig & Config() override;
    IInputAndroid * Android() override;

private:
    class PlayerInput;

    // InputDevices
    void Read(InputSample & sample) const override;
    void Connect(const InputSample & from, const InputSample & to) override;
    bool IsDocked() const override;

    IInput & m_input;
    HIDCore & m_hid_core;
    MovieSession m_session;
    std::array<std::unique_ptr<PlayerInput>, INPUT_MAX_PLAYERS> m_controllers;
    std::mutex m_callback_mutex;
    std::function<void()> m_new_sample_callback;
};

} // namespace Core::HID::Movie
