#include "mii_editor.h"
#include "rml_events.h"
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>
#include <cmath>
#include <nxemu/ui/i18n/translation.h>

namespace
{
constexpr float kScreenWidth = 1280.0f;
constexpr float kScreenHeight = 720.0f;

std::string Escape(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text)
    {
        switch (c)
        {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c; break;
        }
    }
    return out;
}
} // namespace

MiiEditor::MiiEditor(Rml::Element * host) :
    m_host(host)
{
    if (m_host == nullptr)
    {
        return;
    }
    m_host->SetInnerRML("<div id=\"mii-screen\"><div id=\"mii-title\" /><div id=\"mii-rule\" /><div id=\"mii-body\" /><div id=\"mii-legend\" /></div>");
    m_screen = m_host->GetElementById("mii-screen");
    m_title = m_host->GetElementById("mii-title");
    m_body = m_host->GetElementById("mii-body");
    m_legend = m_host->GetElementById("mii-legend");

    UiEvents::Listen(m_body, "click", [this](Rml::Event & event) {
        if (UiEvents::ClosestWithClass(event.GetTargetElement(), "mii-button") != nullptr)
        {
            Done();
        }
    });
    UiEvents::Listen(m_legend, "click", [this](Rml::Event & event) {
        if (UiEvents::ClosestWithClass(event.GetTargetElement(), "osk-legend-item") != nullptr)
        {
            Done();
        }
    });
}

MiiEditor::~MiiEditor()
{
    Abandon();
}

void MiiEditor::Push(Command command) const
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    m_commands.push_back(command);
}

void MiiEditor::Close()
{
    Command command{Command::Type::Close};
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = m_generation;
        m_finished = nullptr;
        m_user = nullptr;
    }
    Push(command);
}

void MiiEditor::ShowMiiEdit(void * user_data, SimpleFinishedFn finished) const
{
    Command command{Command::Type::Show};
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        command.generation = ++m_generation;
        m_user = user_data;
        m_finished = finished;
    }
    Push(command);
}

void MiiEditor::Abandon()
{
    {
        std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
        ++m_generation;
        m_finished = nullptr;
        m_user = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_commands.clear();
    }
    Hide();
}

void MiiEditor::Apply(const Command & command)
{
    if (command.type == Command::Type::Show)
    {
        m_shownGeneration = command.generation;
        m_visible = true;
        m_closing = false;
        m_input.Reset();
        Render();
        return;
    }
    if (command.generation == m_shownGeneration)
    {
        Hide();
    }
}

void MiiEditor::Hide()
{
    m_visible = false;
    if (m_screen != nullptr)
    {
        m_screen->SetClass("shown", false);
    }
    if (m_host != nullptr)
    {
        m_host->SetClass("shown", false);
    }
}

void MiiEditor::Done()
{
    if (!m_visible)
    {
        return;
    }
    Hide();
    // The callback runs under the lock, as the keyboard's: a Close() from the emulation thread
    // waits for it, so the applet is not freed while it finishes. The lock is recursive because
    // finishing can close the editor on this thread.
    std::lock_guard<std::recursive_mutex> lock(m_callbackMutex);
    if (m_generation != m_shownGeneration || m_finished == nullptr)
    {
        return;
    }
    const SimpleFinishedFn finished = m_finished;
    void * const user = m_user;
    m_finished = nullptr;
    m_user = nullptr;
    finished(user);
}

void MiiEditor::Update(ISystemModules * modules)
{
    std::deque<Command> commands;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        commands.swap(m_commands);
    }
    for (const Command & command : commands)
    {
        Apply(command);
    }
    if (!m_visible)
    {
        return;
    }
    if (modules == nullptr)
    {
        // The game was stopped: go at once rather than when its modules are released.
        Abandon();
        return;
    }
    LayoutScreen();
    for (AppletButton button : m_input.Poll(*modules))
    {
        m_closing = m_closing || button == AppletButton::A || button == AppletButton::B;
    }
    if (m_closing && !m_input.Held(AppletButton::A) && !m_input.Held(AppletButton::B))
    {
        Done();
        return;
    }
    if (m_input.ActiveController() != m_legendController || m_input.ActiveStyle() != m_legendStyle)
    {
        Render();
    }
}

void MiiEditor::LayoutScreen()
{
    if (m_screen == nullptr)
    {
        return;
    }
    const Rml::Vector2f area = m_host->GetBox().GetSize(Rml::BoxArea::Border);
    if (area.x <= 0.0f || area.y <= 0.0f || (area.x == m_layoutWidth && area.y == m_layoutHeight))
    {
        return;
    }
    m_layoutWidth = area.x;
    m_layoutHeight = area.y;
    float width = area.x;
    float height = width * kScreenHeight / kScreenWidth;
    if (height > area.y)
    {
        height = area.y;
        width = height * kScreenWidth / kScreenHeight;
    }
    m_screen->SetProperty(Rml::PropertyId::Left, Rml::Property(std::floor((area.x - width) / 2.0f), Rml::Unit::PX));
    m_screen->SetProperty(Rml::PropertyId::Top, Rml::Property(std::floor((area.y - height) / 2.0f), Rml::Unit::PX));
    m_screen->SetProperty(Rml::PropertyId::Width, Rml::Property(std::round(width), Rml::Unit::PX));
    m_screen->SetProperty(Rml::PropertyId::Height, Rml::Property(std::round(height), Rml::Unit::PX));
    m_screen->SetProperty(Rml::PropertyId::FontSize, Rml::Property(height / kScreenHeight, Rml::Unit::PX));
}

void MiiEditor::Render()
{
    if (!m_visible || m_screen == nullptr)
    {
        return;
    }
    m_host->SetClass("shown", true);
    m_screen->SetClass("shown", true);
    m_title->SetInnerRML(Escape(Tr("Mii")));
    m_body->SetInnerRML("<div class=\"mii-message\"><div class=\"mii-message-title\">" + Escape(Tr("A firmware is required to create or edit Miis.")) +
                        "</div><div class=\"mii-message-text\">" +
                        Escape(Tr("To create or edit Miis, install the console's firmware, then choose Real applet for Mii Edit in the Advanced settings. Continuing leaves your Miis as they are, or adds a random Mii with your profile name when the game asks for a new one.")) +
                        "</div><div class=\"mii-button selected\"><span>" + Escape(Tr("Done")) + "</span></div></div>");
    m_legendController = m_input.ActiveController();
    m_legendStyle = m_input.ActiveStyle();
    m_legend->SetInnerRML(AppletControllerRml(m_legendController, m_legendStyle) +
                          "<div class=\"osk-legend-spacer\" /><div class=\"osk-legend-item\">" + AppletButtonRml("a") + "<span>" + Escape(Tr("Done")) +
                          "</span></div>");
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
