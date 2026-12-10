#include "applet_input.h"
#include <nxemu-module-spec/operating_system.h>

namespace
{
constexpr uint64_t kRepeatDelayMs = 400;
constexpr uint64_t kRepeatIntervalMs = 70;
constexpr float kStickThreshold = 0.5f;

constexpr NativeButtonValues kButtonMap[] = {
    NativeButtonValues::A,
    NativeButtonValues::B,
    NativeButtonValues::X,
    NativeButtonValues::Y,
    NativeButtonValues::L,
    NativeButtonValues::R,
    NativeButtonValues::ZL,
    NativeButtonValues::ZR,
    NativeButtonValues::Plus,
    NativeButtonValues::Minus,
    NativeButtonValues::LStick,
    NativeButtonValues::RStick,
    NativeButtonValues::DLeft,
    NativeButtonValues::DUp,
    NativeButtonValues::DRight,
    NativeButtonValues::DDown,
};

bool Repeats(AppletButton button)
{
    return button == AppletButton::Left || button == AppletButton::Up || button == AppletButton::Right || button == AppletButton::Down ||
           button == AppletButton::L || button == AppletButton::R || button == AppletButton::B;
}
} // namespace

void AppletInput::Reset()
{
    m_primed = false;
}

IInputMapping & AppletMapping(ISystemModules & modules, NpadIdType id)
{
    return modules.Input().Config().Mapping(id == NpadIdType::Handheld ? INPUT_PLAYER_HANDHELD : static_cast<uint32_t>(id));
}

std::array<bool, static_cast<size_t>(AppletButton::Count)> AppletInput::ReadButtons(ISystemModules & modules)
{
    IOperatingSystem & os = modules.OperatingSystem();
    std::array<bool, static_cast<size_t>(AppletButton::Count)> down{};
    bool found = false;
    bool activeConnected = false;
    NpadIdType firstConnected = NpadIdType::Invalid;
    NpadStyleIndex firstStyle = NpadStyleIndex::None;
    for (NpadIdType id : {NpadIdType::Player1, NpadIdType::Player2, NpadIdType::Player3, NpadIdType::Player4, NpadIdType::Player5, NpadIdType::Player6,
                          NpadIdType::Player7, NpadIdType::Player8, NpadIdType::Handheld})
    {
        IEmulatedController & pad = os.GetEmulatedController(id);
        if (!pad.IsConnected())
        {
            continue;
        }
        if (firstConnected == NpadIdType::Invalid)
        {
            firstConnected = id;
            firstStyle = pad.GetNpadStyleIndex();
        }
        activeConnected = activeConnected || id == m_active;
        std::array<bool, static_cast<size_t>(AppletButton::Count)> padDown{};
        const IInputMapping & mapping = AppletMapping(modules, id);
        button_status_t buttons[static_cast<size_t>(NativeButtonValues::NumButtons)]{};
        mapping.GetButtonsStatus(buttons, static_cast<uint32_t>(NativeButtonValues::NumButtons));
        for (size_t index = 0; index < std::size(kButtonMap); ++index)
        {
            padDown[index] = buttons[static_cast<size_t>(kButtonMap[index])].value;
        }
        const SticksValues sticks = mapping.GetSticksValues();
        for (const StickStatus & stick : sticks.status)
        {
            padDown[static_cast<size_t>(AppletButton::Left)] |= stick.x.value < -kStickThreshold;
            padDown[static_cast<size_t>(AppletButton::Right)] |= stick.x.value > kStickThreshold;
            padDown[static_cast<size_t>(AppletButton::Up)] |= stick.y.value > kStickThreshold;
            padDown[static_cast<size_t>(AppletButton::Down)] |= stick.y.value < -kStickThreshold;
        }
        bool any = false;
        for (size_t index = 0; index < down.size(); ++index)
        {
            down[index] = down[index] || padDown[index];
            any = any || padDown[index];
        }
        if (any && !found)
        {
            found = true;
            m_active = id;
            m_activeStyle = pad.GetNpadStyleIndex();
            activeConnected = true;
        }
    }
    if (!activeConnected && firstConnected != NpadIdType::Invalid)
    {
        m_active = firstConnected;
        m_activeStyle = firstStyle;
    }
    return down;
}

std::vector<AppletButton> AppletInput::Poll(ISystemModules & modules)
{
    const std::array<bool, static_cast<size_t>(AppletButton::Count)> down = ReadButtons(modules);
    const uint64_t now = SDL_GetTicks();
    std::vector<AppletButton> pressed;
    for (size_t index = 0; index < down.size(); ++index)
    {
        const AppletButton button = static_cast<AppletButton>(index);
        if (!down[index])
        {
            m_held[index] = false;
            continue;
        }
        if (!m_held[index])
        {
            m_held[index] = true;
            m_repeatAt[index] = now + kRepeatDelayMs;
            if (m_primed)
            {
                pressed.push_back(button);
            }
        }
        else if (m_primed && Repeats(button) && now >= m_repeatAt[index])
        {
            m_repeatAt[index] = now + kRepeatIntervalMs;
            pressed.push_back(button);
        }
    }
    m_primed = true;
    return pressed;
}

std::string AppletControllerRml(NpadIdType id, NpadStyleIndex style)
{
    // The console's player light patterns, players 1 to 8.
    static const char * const patterns[] = {"1000", "1100", "1110", "1111", "1001", "1010", "1011", "0110"};
    const bool handheld = id == NpadIdType::Handheld || style == NpadStyleIndex::Handheld;
    std::string rml = "<div class=\"osk-player\">";
    const uint32_t player = static_cast<uint32_t>(id);
    if (!handheld && player < std::size(patterns))
    {
        rml += "<div class=\"osk-leds\">";
        for (int led = 0; led < 4; ++led)
        {
            rml += patterns[player][led] == '1' ? "<div class=\"osk-led on\" />" : "<div class=\"osk-led\" />";
        }
        rml += "</div>";
    }
    const char * icon = "pad";
    switch (style)
    {
    case NpadStyleIndex::Handheld: icon = "handheld"; break;
    case NpadStyleIndex::JoyconDual: icon = "joycons"; break;
    case NpadStyleIndex::JoyconLeft: icon = "joycon-left"; break;
    case NpadStyleIndex::JoyconRight: icon = "joycon-right"; break;
    default: break;
    }
    if (handheld)
    {
        icon = "handheld";
    }
    rml += std::string("<img class=\"osk-controller ") + icon + "\" src=\"images/osk/" + icon + ".png\" /></div>";
    return rml;
}

std::string AppletButtonRml(const char * button, const char * extraClass)
{
    return std::string("<img class=\"osk-badge ") + extraClass + "\" src=\"images/osk/button-" + button + ".png\" />";
}
