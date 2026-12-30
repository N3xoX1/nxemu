#include "hotkeys.h"
#include <array>
#include <common/std_string.h>
#include <iterator>
#include <nxemu/settings/ui_settings.h>
#include <unordered_map>

namespace
{
constexpr const char * kGamepad = "Gamepad\\";

std::string StoredShortcut(const std::string & name)
{
    const StringMap::const_iterator stored = uiSettings.shortcuts.find(name);
    return stored != uiSettings.shortcuts.end() ? stored->second : std::string();
}

void StoreShortcut(const std::string & name, const std::string & value)
{
    if (value.empty())
    {
        uiSettings.shortcuts.erase(name);
    }
    else
    {
        uiSettings.shortcuts[name] = value;
    }
    SaveUISetting();
}

struct State
{
    std::array<Shortcut, std::size(Hotkeys::kAll)> shortcuts;
    std::array<Hotkeys::GamepadShortcut, std::size(Hotkeys::kAll)> gamepads;
    unsigned revision = 0;
};

State & Current()
{
    static State state = [] {
        State read;
        for (const Hotkeys::Info & info : Hotkeys::kAll)
        {
            const std::string storedKey = StoredShortcut(info.name);
            const Shortcut chosen = Shortcut::Parse(storedKey);
            read.shortcuts[static_cast<size_t>(info.id)] = storedKey == "None" ? Shortcut{} : Hotkeys::Usable(chosen) ? chosen : Hotkeys::Default(info.id);
            const std::string stored = StoredShortcut(std::string(kGamepad) + info.name);
            if (info.inGame && stored.size() > 33 && stored[32] == ':')
            {
                try
                {
                    size_t used = 0;
                    const uint64_t buttons = std::stoull(stored.substr(33), &used, 16);
                    if (used == stored.size() - 33 && stored.substr(0, 32).find_first_not_of("0123456789abcdef") == std::string::npos)
                    {
                        read.gamepads[static_cast<size_t>(info.id)] = {stored.substr(0, 32), buttons};
                    }
                }
                catch (const std::exception &)
                {
                }
            }
        }
        return read;
    }();
    return state;
}
} // namespace

Shortcut Hotkeys::Default(HotkeyId id)
{
    switch (id)
    {
    case HotkeyId::LoadFile: return {SDLK_O, true};
    case HotkeyId::Settings: return {SDLK_T, true};
    case HotkeyId::Controllers: return {SDLK_C, true};
    case HotkeyId::Exit: return {SDLK_Q, true};
    case HotkeyId::Fullscreen: return CommandKeyboard() ? Shortcut{SDLK_F, true, false, true} : Shortcut{SDLK_F11};
    case HotkeyId::ExitFullscreen: return {SDLK_ESCAPE};
    case HotkeyId::HideUi: return {SDLK_F4};
    case HotkeyId::Performance: return {SDLK_F3};
    case HotkeyId::PauseOrContinue: return {SDLK_F2};
    case HotkeyId::Stop: return {SDLK_F5};
    case HotkeyId::DockedMode: return {SDLK_F10};
    case HotkeyId::SpeedLimit: return {SDLK_U, true};
#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
    case HotkeyId::PerformanceCapture: return {SDLK_F9};
#endif
    }
    return {};
}

Shortcut Hotkeys::Get(HotkeyId id)
{
    return Current().shortcuts[static_cast<size_t>(id)];
}

bool Hotkeys::Usable(const Shortcut & shortcut)
{
    return shortcut.key != SDLK_UNKNOWN &&
           (shortcut.ctrl || shortcut.alt || shortcut.key == SDLK_ESCAPE || (shortcut.key >= SDLK_F1 && shortcut.key <= SDLK_F12));
}

const Hotkeys::Info * Hotkeys::Holder(const Shortcut & shortcut, HotkeyId except)
{
    if (shortcut.key == SDLK_UNKNOWN)
    {
        return nullptr;
    }
    for (const Info & info : kAll)
    {
        if (info.id != except && Get(info.id) == shortcut)
        {
            return &info;
        }
    }
    return nullptr;
}

void Hotkeys::Set(HotkeyId id, const Shortcut & shortcut)
{
    State & state = Current();
    state.shortcuts[static_cast<size_t>(id)] = shortcut;
    state.revision++;
    StoreShortcut(kAll[static_cast<size_t>(id)].name, shortcut.key == SDLK_UNKNOWN ? "None" : shortcut == Default(id) ? std::string() : shortcut.Text());
}

void Hotkeys::RestoreDefaults()
{
    for (const Info & info : kAll)
    {
        if (!(Get(info.id) == Default(info.id)))
        {
            Set(info.id, Default(info.id));
        }
        if (GetGamepad(info.id).buttons != 0)
        {
            SetGamepad(info.id, {});
        }
    }
}

unsigned Hotkeys::Revision()
{
    return Current().revision;
}

std::string Hotkeys::GamepadShortcut::Label() const
{
    if (buttons == 0)
    {
        return Tr("Not assigned");
    }
    std::string label;
    for (int button = 0; button < 64; ++button)
    {
        if ((buttons & (uint64_t{1} << button)) == 0)
        {
            continue;
        }
        if (!label.empty())
        {
            label += " + ";
        }
        label += Tr("Button %1", {std::to_string(button + 1)});
    }
    return label;
}

Hotkeys::GamepadShortcut Hotkeys::TrackGamepad(const SDL_Event & event)
{
    static std::unordered_map<SDL_JoystickID, uint64_t> held;
    if (event.type == SDL_EVENT_JOYSTICK_REMOVED)
    {
        held.erase(event.jdevice.which);
        return {};
    }
    if ((event.type != SDL_EVENT_JOYSTICK_BUTTON_DOWN && event.type != SDL_EVENT_JOYSTICK_BUTTON_UP) || event.jbutton.button >= 64)
    {
        return {};
    }
    SDL_Joystick * joystick = SDL_GetJoystickFromID(event.jbutton.which);
    if (joystick == nullptr)
    {
        return {};
    }
    char guid[33];
    SDL_GUIDToString(SDL_GetJoystickGUID(joystick), guid, sizeof(guid));
    uint64_t & buttons = held[event.jbutton.which];
    const uint64_t bit = uint64_t{1} << event.jbutton.button;
    if (event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN)
    {
        buttons |= bit;
    }
    GamepadShortcut chord{guid, buttons};
    if (event.type == SDL_EVENT_JOYSTICK_BUTTON_UP)
    {
        buttons &= ~bit;
    }
    return chord;
}

Hotkeys::GamepadShortcut Hotkeys::GetGamepad(HotkeyId id)
{
    return Current().gamepads[static_cast<size_t>(id)];
}

const Hotkeys::Info * Hotkeys::GamepadHolder(const GamepadShortcut & shortcut, HotkeyId except)
{
    if (shortcut.buttons == 0)
    {
        return nullptr;
    }
    for (const Info & info : kAll)
    {
        if (info.inGame && info.id != except && GetGamepad(info.id) == shortcut)
        {
            return &info;
        }
    }
    return nullptr;
}

void Hotkeys::SetGamepad(HotkeyId id, const GamepadShortcut & shortcut)
{
    if (!kAll[static_cast<size_t>(id)].inGame)
    {
        return;
    }
    State & state = Current();
    state.gamepads[static_cast<size_t>(id)] = shortcut;
    state.revision++;
    StoreShortcut(std::string(kGamepad) + kAll[static_cast<size_t>(id)].name,
                  shortcut.buttons == 0 ? std::string() : stdstr_f("%s:%llx", shortcut.guid.c_str(), static_cast<unsigned long long>(shortcut.buttons)));
}
