#include "applet_message.h"
#include "rml_events.h"
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <nxemu/ui/i18n/translation.h>

namespace
{

// Escapes text for RML; line breaks become <br/>.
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
        case '\n': out += "<br/>"; break;
        case '\r': break;
        default: out += c; break;
        }
    }
    return out;
}

// The code the console shows for a result: 2000 + module, then the description (e.g. 2168-0002).
std::string ErrorCodeText(uint32_t result)
{
    char text[16];
    std::snprintf(text, sizeof(text), "%04u-%04u", 2000u + (result & 0x1FFu), (result >> 9) & 0x1FFFu);
    return text;
}

// The time of an error in the user's language, as the console's error history shows it.
std::string ErrorTimeText(int64_t time)
{
    const std::time_t value = static_cast<std::time_t>(time);
    std::tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &value) != 0)
    {
        return {};
    }
#else
    if (localtime_r(&value, &local) == nullptr)
    {
        return {};
    }
#endif
    // TRANSLATORS: strftime format of the date and time an error occurred.
    const std::string format = Tr("%m/%d/%Y %H:%M");
    char text[64];
    const size_t length = std::strftime(text, sizeof(text), format.c_str(), &local);
    return std::string(text, length);
}

std::string ErrorCodeRml(uint32_t result)
{
    return "<div class=\"msg-error-code\">" + Escape(Tr("Error Code: %1", {ErrorCodeText(result)})) + "</div>";
}

// What the console says when the game gives no text of its own.
std::string GenericErrorRml()
{
    return "<div class=\"msg-error-message\">" + Escape(Tr("An error has occurred.")) + "</div><div class=\"msg-error-message\">" +
           Escape(Tr("If the problem persists, visit the Nintendo support website:\nsupport.nintendo.com/switch/error")) + "</div>";
}

std::string ButtonRml(int index, bool selected, const std::string & label)
{
    return "<div class=\"osk-dialog-button" + std::string(selected ? " selected" : "") + "\" id=\"msg-button-" + std::to_string(index) + "\">" +
           Escape(label) + "</div>";
}
} // namespace

AppletMessage::AppletMessage(Rml::Element * host) :
    m_host(host)
{
    if (m_host == nullptr)
    {
        return;
    }
    m_host->SetInnerRML("<div id=\"msg-screen\"><img id=\"msg-backdrop\" class=\"applet-backdrop\" /><div id=\"msg-title\" /><div id=\"msg-rule\" />"
                        "<div id=\"msg-body\" /><div id=\"msg-footer-rule\" /><div id=\"msg-legend\" /></div>");
    m_screen = m_host->GetElementById("msg-screen");
    m_backdrop = m_host->GetElementById("msg-backdrop");
    m_title = m_host->GetElementById("msg-title");
    m_body = m_host->GetElementById("msg-body");
    m_legend = m_host->GetElementById("msg-legend");

    UiEvents::Listen(m_body, "click", [this](Rml::Event & event) {
        Rml::Element * target = event.GetTargetElement();
        if (Rml::Element * button = UiEvents::ClosestWithClass(target, "osk-dialog-button"))
        {
            const std::string id = button->GetId();
            m_focus = id.size() > 11 ? id.back() - '0' : 0;
            Activate();
        }
        else if (UiEvents::ClosestWithClass(target, "msg-button") != nullptr)
        {
            Activate();
        }
    });
    UiEvents::Listen(m_legend, "click", [this](Rml::Event & event) {
        if (UiEvents::ClosestWithClass(event.GetTargetElement(), "osk-legend-item") != nullptr)
        {
            Done();
        }
    });
}

AppletMessage::~AppletMessage()
{
    // What holds the background may already be gone; its images go with it.
    m_backdropImage.Forget();
    Abandon();
}

void AppletMessage::SetBackdrop(std::function<std::string()> capture, std::function<void(const std::string &)> release)
{
    m_backdropImage.SetSource(std::move(capture), std::move(release));
}

void AppletMessage::Push(Command command) const
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    m_commands.push_back(std::move(command));
}

void AppletMessage::Close()
{
    Command command{Command::Type::Close};
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        command.generation = m_generation;
        m_finished = nullptr;
        m_user = nullptr;
    }
    Push(std::move(command));
}

void AppletMessage::Show(Command command, void * user_data, SimpleFinishedFn finished) const
{
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        command.generation = ++m_generation;
        m_user = user_data;
        m_finished = finished;
    }
    Push(std::move(command));
}

void AppletMessage::ShowMiiEdit(void * user_data, SimpleFinishedFn finished) const
{
    Show(Command{Command::Type::Show, 0, Kind::MiiEdit}, user_data, finished);
}

void AppletMessage::ShowError(uint32_t result_raw, void * user_data, SimpleFinishedFn finished) const
{
    Show(Command{Command::Type::Show, 0, Kind::ErrorDialog, result_raw}, user_data, finished);
}

void AppletMessage::ShowErrorWithTimestamp(uint32_t result_raw, int64_t time_unix_seconds, void * user_data, SimpleFinishedFn finished) const
{
    Show(Command{Command::Type::Show, 0, Kind::ErrorPage, result_raw, time_unix_seconds}, user_data, finished);
}

void AppletMessage::ShowCustomErrorText(uint32_t result_raw, const char * dialog_text_utf8, const char * fullscreen_text_utf8, void * user_data, SimpleFinishedFn finished) const
{
    Show(Command{Command::Type::Show, 0, Kind::ErrorDialog, result_raw, 0, dialog_text_utf8 != nullptr ? dialog_text_utf8 : "",
                 fullscreen_text_utf8 != nullptr ? fullscreen_text_utf8 : ""},
         user_data, finished);
}

void AppletMessage::Abandon()
{
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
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

void AppletMessage::Apply(const Command & command)
{
    if (command.type == Command::Type::Show)
    {
        m_shown = command;
        m_visible = true;
        m_details = false;
        m_focus = 0;
        m_closing = false;
        m_input.Reset();
        if (command.kind == Kind::ErrorDialog)
        {
            m_backdropImage.Show(m_backdrop);
        }
        else
        {
            m_backdropImage.Hide(m_backdrop);
        }
        Render();
        return;
    }
    if (command.generation == m_shown.generation)
    {
        Hide();
    }
}

void AppletMessage::Hide()
{
    m_visible = false;
    m_backdropImage.Release(m_backdrop);
    m_screenFit.Reset();
    if (m_screen != nullptr)
    {
        m_screen->SetClass("shown", false);
    }
    if (m_host != nullptr)
    {
        m_host->SetClass("shown", false);
    }
}

void AppletMessage::Done()
{
    if (!m_visible)
    {
        return;
    }
    Hide();
    SimpleFinishedFn finished = nullptr;
    void * user = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        if (m_generation != m_shown.generation)
        {
            return;
        }
        std::swap(finished, m_finished);
        std::swap(user, m_user);
    }
    if (finished != nullptr)
    {
        finished(user);
    }
}

void AppletMessage::Activate()
{
    if (m_shown.kind == Kind::ErrorDialog && !m_details && m_focus == 1)
    {
        m_details = true;
        m_focus = 0;
        Render();
        return;
    }
    Done();
}

void AppletMessage::MoveFocus(int step)
{
    // Only the dialog with a Details button has two buttons.
    if (m_shown.kind != Kind::ErrorDialog || m_details || m_shown.fullscreenText.empty())
    {
        return;
    }
    const int focus = m_focus + step < 0 ? 0 : (m_focus + step > 1 ? 1 : m_focus + step);
    if (focus != m_focus)
    {
        m_focus = focus;
        Render();
    }
}

void AppletMessage::Update(IOperatingSystem * os)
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
    if (os == nullptr)
    {
        // The game was stopped: go at once rather than when its modules are released.
        Abandon();
        return;
    }
    if (m_screen != nullptr)
    {
        m_screen->SetClass("shown", m_screenFit.Fit(m_host, m_screen));
    }
    for (AppletButton button : m_input.Poll(*os))
    {
        switch (button)
        {
        case AppletButton::A:
            // The dated page only answers B, as on the console.
            if (m_shown.kind == Kind::ErrorPage)
            {
                break;
            }
            if (m_shown.kind == Kind::ErrorDialog && !m_details && m_focus == 1)
            {
                Activate();
            }
            else
            {
                m_closing = true;
            }
            break;
        case AppletButton::B: m_closing = true; break;
        case AppletButton::Left: MoveFocus(-1); break;
        case AppletButton::Right: MoveFocus(1); break;
        default: break;
        }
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

std::string AppletMessage::ErrorRml() const
{
    if (m_shown.kind == Kind::ErrorPage)
    {
        return "<div class=\"msg-error-page\">" + ErrorCodeRml(m_shown.result) + GenericErrorRml() + "</div>";
    }
    if (m_details)
    {
        return "<div class=\"msg-veil\"><div class=\"msg-details-text\">" + ErrorCodeRml(m_shown.result) + "<div class=\"msg-error-message\">" +
               Escape(m_shown.fullscreenText) + "</div></div><div class=\"msg-details-ok\">" + ButtonRml(0, true, Tr("OK")) + "</div></div>";
    }
    std::string text = ErrorCodeRml(m_shown.result);
    std::string buttons;
    if (m_shown.dialogText.empty())
    {
        text += GenericErrorRml();
    }
    else
    {
        text += "<div class=\"msg-error-message centered\">" + Escape(m_shown.dialogText) + "</div>";
    }
    if (m_shown.fullscreenText.empty())
    {
        buttons = ButtonRml(0, true, Tr("OK"));
    }
    else
    {
        buttons = ButtonRml(0, m_focus == 0, Tr("Close")) + ButtonRml(1, m_focus == 1, Tr("Details"));
    }
    return "<div class=\"msg-veil\"><div class=\"osk-dialog-box msg-error-box\"><div class=\"osk-dialog-text\">" + text +
           "</div><div class=\"osk-dialog-buttons\">" + buttons + "</div></div></div>";
}

void AppletMessage::Render()
{
    if (!m_visible || m_screen == nullptr)
    {
        return;
    }
    m_host->SetClass("shown", true);
    m_screen->SetClass("error", m_shown.kind != Kind::MiiEdit);
    m_screen->SetClass("overlay", m_shown.kind == Kind::ErrorDialog);
    m_legendController = m_input.ActiveController();
    m_legendStyle = m_input.ActiveStyle();

    if (m_shown.kind == Kind::MiiEdit)
    {
        m_title->SetInnerRML(Escape(Tr("Mii")));
        m_body->SetInnerRML("<div class=\"msg-message\"><div class=\"msg-message-title\">" + Escape(Tr("A firmware is required to create or edit Miis.")) +
                            "</div><div class=\"msg-message-text\">" +
                            Escape(Tr("Install the console's firmware to use the Mii editor. Until then, games use the guest Miis.")) +
                            "</div><div class=\"msg-button selected\"><span>" + Escape(Tr("Done")) + "</span></div></div>");
        m_legend->SetInnerRML(AppletControllerRml(m_legendController, m_legendStyle) +
                              "<div class=\"osk-legend-spacer\" /><div class=\"osk-legend-item\">" + AppletButtonRml("a") + "<span>" + Escape(Tr("Done")) +
                              "</span></div>");
        return;
    }
    if (m_shown.kind == Kind::ErrorPage)
    {
        const std::string time = m_shown.time != 0 ? ErrorTimeText(m_shown.time) : std::string();
        m_title->SetInnerRML(Escape(time.empty() ? Tr("Error") : Tr("Error occurred on %1", {time})));
        m_legend->SetInnerRML(AppletControllerRml(m_legendController, m_legendStyle) +
                              "<div class=\"osk-legend-spacer\" /><div class=\"osk-legend-item\">" + AppletButtonRml("b") + "<span>" + Escape(Tr("Back")) +
                              "</span></div>");
    }
    m_body->SetInnerRML(ErrorRml());
}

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
