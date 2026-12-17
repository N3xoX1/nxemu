#pragma once
#include "applet_input.h"
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <nxemu-module-spec/operating_system.h>
#include <string>

namespace Rml
{
class Element;
} // namespace Rml
union SDL_Event;

// Shown in place of the console's error applet. The game carries on once the player closes it.
class AppletMessage final :
    public IErrorApplet
{
public:
    explicit AppletMessage(Rml::Element * host);
    ~AppletMessage();

    // IErrorApplet
    void Close() override;
    void ShowError(uint32_t error_category, uint32_t error_number, void * user_data, SimpleFinishedFn finished) const override;
    void ShowErrorWithTimestamp(uint32_t error_category, uint32_t error_number, int64_t time_unix_seconds, void * user_data, SimpleFinishedFn finished) const override;
    void ShowCustomErrorText(uint32_t error_category, uint32_t error_number, const char * dialog_text_utf8, const char * fullscreen_text_utf8, void * user_data, SimpleFinishedFn finished) const override;

    void Update(ISystemModules * modules);
    // Desktop only: defined with the other SDL key handling in views/applet_keys.cpp.
    bool HandleEvent(const SDL_Event & event);
    bool Visible() const { return m_visible; }
    // The emulated system is going away: forget its applet without answering it.
    void Abandon();
    // Where the error dialogs' background comes from, as for the software keyboard.
    void SetBackdrop(std::function<std::string()> capture, std::function<void(const std::string &)> release);
    // As for the software keyboard.
    void SetWake(std::function<void()> wake) { m_wake = std::move(wake); }

private:
    AppletMessage(const AppletMessage &) = delete;
    AppletMessage & operator=(const AppletMessage &) = delete;

    enum class Kind
    {
        // A dialog over the game's blurred picture; its Details button opens the full-screen text.
        ErrorDialog,
        // A page dated with the time of the error.
        ErrorPage,
    };

    struct Command
    {
        enum class Type
        {
            Show,
            Close,
        } type;
        uint64_t generation = 0;
        Kind kind = Kind::ErrorDialog;
        uint32_t category = 0;
        uint32_t number = 0;
        int64_t time = 0;
        std::string dialogText;
        std::string fullscreenText;
    };

    void Show(Command command, void * user_data, SimpleFinishedFn finished) const;
    void Push(Command command) const;
    void Apply(const Command & command);
    void Hide();
    void Render();
    std::string ErrorRml() const;
    // A, or a click on a button: the focused button's action.
    void Activate();
    void MoveFocus(int step);
    void Done();

    Rml::Element * const m_host;
    Rml::Element * m_screen = nullptr;
    Rml::Element * m_backdrop = nullptr;
    Rml::Element * m_title = nullptr;
    Rml::Element * m_body = nullptr;
    Rml::Element * m_legend = nullptr;

    // Shared with the emulated system's threads.
    mutable std::mutex m_queueMutex;
    mutable std::deque<Command> m_commands;
    mutable std::recursive_mutex m_callbackMutex;
    mutable uint64_t m_generation = 0;
    mutable void * m_user = nullptr;
    mutable SimpleFinishedFn m_finished = nullptr;
    std::function<void()> m_wake;

    // Interface thread state.
    Command m_shown{Command::Type::Show};
    bool m_visible = false;
    bool m_details = false;
    int m_focus = 0;
    // The screen closes once A or B is released, so the game does not see the press.
    bool m_closing = false;
    AppletScreenFit m_screenFit;
    AppletInput m_input;
    AppletBackdrop m_backdropImage;
    NpadIdType m_legendController = NpadIdType::Invalid;
    NpadStyleIndex m_legendStyle = NpadStyleIndex::None;
};
