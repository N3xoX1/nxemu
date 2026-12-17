#include "applet_input.h"
#include <RmlUi/Core/Element.h>
#include <chrono>
#include <cmath>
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
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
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

std::vector<uint8_t> ReadGamePicture(IVideo & video, uint32_t & width, uint32_t & height)
{
    width = 0;
    height = 0;
    std::vector<uint8_t> pixels(video.GetLinearAppletCaptureBuffer(nullptr, 0, &width, &height));
    const uint32_t size = static_cast<uint32_t>(pixels.size());
    if (size == 0 || video.GetLinearAppletCaptureBuffer(pixels.data(), size, &width, &height) != size || size < static_cast<size_t>(width) * height * 4)
    {
        return {};
    }
    return pixels;
}

void AppletBackdrop::SetSource(std::function<std::string()> capture, std::function<void(const std::string &)> release)
{
    m_capture = std::move(capture);
    m_release = std::move(release);
}

void AppletBackdrop::Show(Rml::Element * image)
{
    if (image == nullptr)
    {
        return;
    }
    if (m_source.empty() && m_capture)
    {
        m_source = m_capture();
        if (!m_source.empty())
        {
            image->SetAttribute("src", m_source);
        }
    }
    image->SetClass("shown", !m_source.empty());
}

void AppletBackdrop::Hide(Rml::Element * image)
{
    if (image != nullptr)
    {
        image->SetClass("shown", false);
    }
}

void AppletBackdrop::Release(Rml::Element * image)
{
    if (m_source.empty())
    {
        return;
    }
    if (image != nullptr)
    {
        image->SetClass("shown", false);
        image->RemoveAttribute("src");
    }
    if (m_release)
    {
        m_release(m_source);
    }
    m_source.clear();
}

bool AppletScreenFit::Fit(Rml::Element * host, Rml::Element * screen)
{
    constexpr float kScreenWidth = 1280.0f;
    constexpr float kScreenHeight = 720.0f;
    if (host == nullptr || screen == nullptr)
    {
        return false;
    }
    const Rml::Vector2f area = host->GetBox().GetSize(Rml::BoxArea::Border);
    if (area.x <= 0.0f || area.y <= 0.0f)
    {
        return false;
    }
    if (area.x == m_width && area.y == m_height)
    {
        return true;
    }
    m_width = area.x;
    m_height = area.y;
    // The game keeps the console's 16:9 picture inside the area; the applet covers that picture.
    float width = area.x;
    float height = width * kScreenHeight / kScreenWidth;
    if (height > area.y)
    {
        height = area.y;
        width = height * kScreenWidth / kScreenHeight;
    }
    screen->SetProperty(Rml::PropertyId::Left, Rml::Property(std::floor((area.x - width) / 2.0f), Rml::Unit::PX));
    screen->SetProperty(Rml::PropertyId::Top, Rml::Property(std::floor((area.y - height) / 2.0f), Rml::Unit::PX));
    screen->SetProperty(Rml::PropertyId::Width, Rml::Property(std::round(width), Rml::Unit::PX));
    screen->SetProperty(Rml::PropertyId::Height, Rml::Property(std::round(height), Rml::Unit::PX));
    // One em is one pixel of the console's screen.
    screen->SetProperty(Rml::PropertyId::FontSize, Rml::Property(height / kScreenHeight, Rml::Unit::PX));
    return true;
}
