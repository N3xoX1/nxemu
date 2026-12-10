#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <cstdint>
#include <string>
#include <nxemu-module-spec/input.h>
#include <nxemu-module-spec/operating_system.h>
#include <vector>

// Buttons the applets react to, read from the emulated controller so they follow the player's mapping. Directions
// repeat while held.
enum class AppletButton
{
    A,
    B,
    X,
    Y,
    L,
    R,
    ZL,
    ZR,
    Plus,
    Minus,
    LStick,
    RStick,
    Left,
    Up,
    Right,
    Down,
    Count,
};

class AppletInput final
{
public:
    // The first poll after a reset ignores buttons still held, such as the one that opened the applet.
    void Reset();
    std::vector<AppletButton> Poll(ISystemModules & modules);
    // The last controller pressed, else the first connected one.
    NpadIdType ActiveController() const { return m_active; }
    NpadStyleIndex ActiveStyle() const { return m_activeStyle; }
    bool Held(AppletButton button) const { return m_held[static_cast<size_t>(button)]; }
    // The buttons down right now on every connected controller.
    std::array<bool, static_cast<size_t>(AppletButton::Count)> ReadButtons(ISystemModules & modules);

private:

    std::array<bool, static_cast<size_t>(AppletButton::Count)> m_held{};
    std::array<uint64_t, static_cast<size_t>(AppletButton::Count)> m_repeatAt{};
    bool m_primed = false;
    NpadIdType m_active = NpadIdType::Player1;
    NpadStyleIndex m_activeStyle = NpadStyleIndex::Fullkey;
};

// The input module mapping of a player or the handheld controller.
IInputMapping & AppletMapping(ISystemModules & modules, NpadIdType id);
// Legend icon of the controller in use, with its player lights.
std::string AppletControllerRml(NpadIdType id, NpadStyleIndex style);
// Button badge: a, b, x, y, l, r or plus.
std::string AppletButtonRml(const char * button, const char * extraClass = "");
