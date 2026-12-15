#pragma once
#include "applet_input.h"
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <nxemu-module-spec/operating_system.h>

namespace Rml
{
class Element;
} // namespace Rml
union SDL_Event;

// Shown in place of the console's Mii applet, which needs the firmware: it says so, and the game carries on once the
// player closes it.
class MiiEditor final :
    public IMiiEditApplet
{
public:
    explicit MiiEditor(Rml::Element * host);
    ~MiiEditor();

    // IMiiEditApplet
    void Close() override;
    void ShowMiiEdit(void * user_data, SimpleFinishedFn finished) const override;

    void Update(ISystemModules * modules);
    // Desktop only: defined with the other SDL key handling in views/applet_keys.cpp.
    bool HandleEvent(const SDL_Event & event);
    bool Visible() const { return m_visible; }
    // The emulated system is going away: forget its applet without answering it.
    void Abandon();
    // As for the software keyboard.
    void SetWake(std::function<void()> wake) { m_wake = std::move(wake); }

private:
    MiiEditor(const MiiEditor &) = delete;
    MiiEditor & operator=(const MiiEditor &) = delete;

    struct Command
    {
        enum class Type
        {
            Show,
            Close,
        } type;
        uint64_t generation = 0;
    };

    void Push(Command command) const;
    void Apply(const Command & command);
    void Hide();
    void Render();
    void Done();

    Rml::Element * const m_host;
    Rml::Element * m_screen = nullptr;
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
    uint64_t m_shownGeneration = 0;
    bool m_visible = false;
    // A or B was pressed: the screen closes on release, so the game does not see the press.
    bool m_closing = false;
    AppletScreenFit m_screenFit;
    AppletInput m_input;
    NpadIdType m_legendController = NpadIdType::Invalid;
    NpadStyleIndex m_legendStyle = NpadStyleIndex::None;
};
