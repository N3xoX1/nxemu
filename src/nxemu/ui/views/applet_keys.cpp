#include <SDL3/SDL.h>
#include <nxemu/ui/applets/applet_message.h>
#include <nxemu/ui/applets/mii_editor.h>
#include <nxemu/ui/applets/software_keyboard.h>
#include <nxemu/ui/host/sdl_input.h>
#include <cstring>
#include <yuzu_common/string_util.h>

// The applets' answers to the host keyboard, which only the desktop has.

namespace
{
// Whether the key types a character, which then comes as a text event. Ctrl, Alt or the system key make a shortcut
// instead; AltGr (right Alt, or Ctrl+Alt on Windows) still types.
bool ProducesText(const SDL_KeyboardEvent & event)
{
    const SDL_Keymod mod = event.mod;
    if ((mod & SDL_KMOD_GUI) != 0 || ((mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT)) != 0 && (mod & (SDL_KMOD_RALT | SDL_KMOD_MODE)) == 0))
    {
        return false;
    }
    const SDL_Keycode key = event.key;
    if ((key & SDLK_SCANCODE_MASK) == 0)
    {
        return key >= SDLK_SPACE && key != SDLK_DELETE;
    }
    switch (key)
    {
    case SDLK_KP_DIVIDE:
    case SDLK_KP_MULTIPLY:
    case SDLK_KP_MINUS:
    case SDLK_KP_PLUS:
        return true;
    default:
        return ((key >= SDLK_KP_1 && key <= SDLK_KP_0) || key == SDLK_KP_PERIOD) && (mod & SDL_KMOD_NUM) != 0;
    }
}

bool UsesKeyboard(IParamPackage * param)
{
    if (param == nullptr)
    {
        return false;
    }
    const char * text = param->Serialize();
    const bool keyboard = text != nullptr && std::strstr(text, "keyboard") != nullptr;
    param->Release();
    return keyboard;
}

// Whether a connected player has a button or stick on the host keyboard.
bool KeyboardDrivesController(ISystemModules & modules)
{
    IOperatingSystem & os = modules.OperatingSystem();
    for (NpadIdType id : {NpadIdType::Player1, NpadIdType::Player2, NpadIdType::Player3, NpadIdType::Player4, NpadIdType::Player5, NpadIdType::Player6,
                          NpadIdType::Player7, NpadIdType::Player8, NpadIdType::Handheld})
    {
        if (!os.GetEmulatedController(id).IsConnected())
        {
            continue;
        }
        const IInputMapping & pad = AppletMapping(modules, id);
        for (uint32_t index = 0; index < static_cast<uint32_t>(NativeButtonValues::NumButtons); ++index)
        {
            if (UsesKeyboard(pad.GetButtonParam(index)))
            {
                return true;
            }
        }
        for (uint32_t index = 0; index < static_cast<uint32_t>(NativeAnalogValues::NumAnalogs); ++index)
        {
            if (UsesKeyboard(pad.GetStickParam(index)))
            {
                return true;
            }
        }
    }
    return false;
}
} // namespace

bool AppletMessage::HandleEvent(const SDL_Event & event)
{
    if (!m_visible)
    {
        return false;
    }
    if (event.type == SDL_EVENT_TEXT_INPUT)
    {
        return true;
    }
    if (event.type != SDL_EVENT_KEY_DOWN)
    {
        return false;
    }
    switch (event.key.key)
    {
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
    case SDLK_SPACE:
        if (m_shown.kind != Kind::ErrorPage)
        {
            Activate();
        }
        return true;
    case SDLK_ESCAPE:
    case SDLK_BACKSPACE:
        Done();
        return true;
    case SDLK_LEFT:
        MoveFocus(-1);
        return true;
    case SDLK_RIGHT:
        MoveFocus(1);
        return true;
    default:
        // Other keys reach the emulated controller, which this screen also reads.
        return false;
    }
}

bool MiiEditor::HandleEvent(const SDL_Event & event)
{
    if (!m_visible)
    {
        return false;
    }
    if (event.type == SDL_EVENT_TEXT_INPUT)
    {
        return true;
    }
    if (event.type != SDL_EVENT_KEY_DOWN)
    {
        return false;
    }
    switch (event.key.key)
    {
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
    case SDLK_SPACE:
    case SDLK_ESCAPE:
    case SDLK_BACKSPACE:
        Done();
        return true;
    default:
        // Other keys reach the emulated controller, which this screen also reads.
        return false;
    }
}

bool SoftwareKeyboard::HandleEvent(const SDL_Event & event, ISystemModules * modules)
{
    if (!m_visible)
    {
        return false;
    }
    if (m_keyboardPad < 0 && modules != nullptr && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_TEXT_INPUT))
    {
        // Read once per showing and again after the mappings change.
        m_keyboardPad = KeyboardDrivesController(*modules) ? 1 : 0;
        if (m_keyboardPad == 0 && (SDL_GetModState() & SDL_KMOD_CAPS) != 0)
        {
            m_capsLock = true;
            m_keysDirty = true;
            Render();
        }
    }
    // When a player plays with the host keyboard, it only drives the controller: no key types.
    const bool navigationOnly = m_keyboardPad == 1;
    if (!navigationOnly && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP))
    {
        // The host's Shift and Caps Lock show on the keys, as if chosen on screen.
        const bool hostShift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
        const bool capsLock = event.key.key == SDLK_CAPSLOCK && event.type == SDL_EVENT_KEY_DOWN ? (event.key.mod & SDL_KMOD_CAPS) != 0 : m_capsLock;
        if (hostShift != m_hostShift || capsLock != m_capsLock)
        {
            m_hostShift = hostShift;
            m_capsLock = capsLock;
            if (capsLock)
            {
                m_shift = false;
            }
            m_keysDirty = true;
            Render();
        }
    }
    if (event.type == SDL_EVENT_TEXT_INPUT)
    {
        // The text of a key that pressed a controller button.
        if (m_dropText || navigationOnly)
        {
            m_dropText = false;
            return true;
        }
        if (!m_dialogShown && !m_waiting && !m_layoutsShown && event.text.text != nullptr)
        {
            Insert(Common::UTF8ToUTF16(event.text.text));
        }
        return true;
    }
    if (event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_KEY_UP)
    {
        return false;
    }
    const SDL_Keycode key = event.key.key;
    if ((key >= SDLK_F1 && key <= SDLK_F12) || (key >= SDLK_F13 && key <= SDLK_F24))
    {
        return false;
    }
    const SDL_Scancode scancode = event.key.scancode;
    if (event.type == SDL_EVENT_KEY_UP)
    {
        if (modules != nullptr)
        {
            ForwardKeyboardEvent(event.key, modules->Input().Host());
        }
        m_controllerKeys.erase(scancode);
        return true;
    }
    if (m_controllerKeys.contains(scancode))
    {
        // Held: the controller repeats it.
        m_dropText = true;
        return true;
    }
    // Without a keyboard player, a key that types goes to the text while there is a text to type in; keys without
    // text, such as the arrows, drive the controller.
    const bool typing = !navigationOnly && !m_dialogShown && !m_waiting && !m_layoutsShown;
    if (modules != nullptr && !event.key.repeat && !(typing && ProducesText(event.key)))
    {
        const std::array<bool, static_cast<size_t>(AppletButton::Count)> before = m_input.ReadButtons(*modules);
        ForwardKeyboardEvent(event.key, modules->Input().Host());
        if (m_input.ReadButtons(*modules) != before)
        {
            m_controllerKeys.insert(scancode);
            m_dropText = true;
            return true;
        }
    }
    m_dropText = false;
    const bool shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
    if (m_dialogShown)
    {
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE)
        {
            CloseDialog(m_dialogFocus);
        }
        else if (key == SDLK_ESCAPE)
        {
            CloseDialog(m_dialogKind == SwkbdTextCheckResultHost::Confirm ? DialogButton::Cancel : DialogButton::Ok);
        }
        else if (key == SDLK_LEFT || key == SDLK_RIGHT || key == SDLK_TAB)
        {
            Press(AppletButton::Left);
        }
        return true;
    }
    if (m_waiting)
    {
        return true;
    }
    if (m_layoutsShown)
    {
        switch (key)
        {
        case SDLK_UP: Press(AppletButton::Up); break;
        case SDLK_DOWN: Press(AppletButton::Down); break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER: CloseLayouts(true); break;
        case SDLK_ESCAPE: CloseLayouts(false); break;
        default: break;
        }
        return true;
    }
    switch (key)
    {
    case SDLK_BACKSPACE:
        // As B: a new press on an empty text closes the keyboard; a held key only erases.
        if (m_text.empty() && !event.key.repeat)
        {
            Cancel();
        }
        else
        {
            Backspace();
        }
        break;
    case SDLK_DELETE:
        Delete();
        break;
    case SDLK_LEFT:
        MoveCursor(-1);
        break;
    case SDLK_RIGHT:
        MoveCursor(1);
        break;
    case SDLK_HOME:
        MoveCursor(-m_cursor);
        break;
    case SDLK_END:
        MoveCursor(static_cast<int>(m_text.size()) - m_cursor);
        break;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        if (shift && m_config.returnKey && m_config.drawType == SwkbdTextDrawTypeHost::Box)
        {
            Insert(u"\n");
        }
        else
        {
            Accept();
        }
        break;
    case SDLK_ESCAPE:
        Cancel();
        break;
    default:
        break;
    }
    return true;
}
