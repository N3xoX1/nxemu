#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <nxemu-module-spec/input.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/video.h>
#include <vector>

namespace Rml
{
class Element;
} // namespace Rml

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

// How much the applets blur the game's picture behind them, in its pixels.
constexpr int kAppletBackdropBlurRadius = 8;

// The picture the console keeps of the game for its applets, as RGBA; empty when there is none.
std::vector<uint8_t> ReadGamePicture(IVideo & video, uint32_t & width, uint32_t & height);

// The game's last picture, blurred, that some applets draw behind them. capture returns an image source holding it
// (empty when there is none), release frees it once the applet closes.
class AppletBackdrop final
{
public:
    AppletBackdrop() = default;
    // Frees nothing: the owner releases the picture while what holds it is still there.
    ~AppletBackdrop() = default;

    void SetSource(std::function<std::string()> capture, std::function<void(const std::string &)> release);
    // Shows the picture in image, taken once per show: it stays still while the applet is open.
    void Show(Rml::Element * image);
    // Hides it but keeps it for the next show.
    void Hide(Rml::Element * image);
    // Hides it and frees it.
    void Release(Rml::Element * image);
    // What holds the pictures is going away: they go with it.
    void Forget() { m_release = nullptr; }

private:
    AppletBackdrop(const AppletBackdrop &) = delete;
    AppletBackdrop & operator=(const AppletBackdrop &) = delete;

    std::function<std::string()> m_capture;
    std::function<void(const std::string &)> m_release;
    std::string m_source;
};

// Fits an applet's 1280x720 console screen into its host, centred at 16:9, its font size making one em one console
// pixel. The host has no size until the frame after it is shown: the screen stays hidden until then, so it never
// shows a frame laid out at the wrong size.
class AppletScreenFit final
{
public:
    // Lays the screen out if the host's size changed; true once the screen has its size and may be shown.
    bool Fit(Rml::Element * host, Rml::Element * screen);
    // The applet closed: the next show lays the screen out again.
    void Reset() { m_width = m_height = 0.0f; }

private:
    float m_width = 0.0f;
    float m_height = 0.0f;
};
