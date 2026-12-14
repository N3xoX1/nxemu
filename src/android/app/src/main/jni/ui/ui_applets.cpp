#include "ui_applets.h"
#include "ui_files.h"
#include "ui_renderer.h"
#include "ui_thread.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Factory.h>
#include <nxemu/ui/applets/applet_message.h>
#include <nxemu/ui/applets/image_blur.h>
#include <nxemu/ui/applets/mii_editor.h>
#include <nxemu/ui/applets/software_keyboard.h>
#include <yuzu_common/android/java_bridge.h>

namespace
{
    // Blurring the picture at a quarter of its size looks the same and takes a sixteenth of the work.
    constexpr int kBackdropShrink = 4;

    // Only used on the UI thread.
    UiApplets * s_applets = nullptr;

    // Java cannot run on a guest core's fiber: the UI thread opens the page.
    void QueueOpenWebPage(const std::string & target, bool file, const std::string & pageArguments)
    {
        UiThread::Instance().Post([target, file, pageArguments] {
            JNIEnv * env = GetEnvForThread();
            if (env == nullptr)
            {
                return;
            }
            jstring page = ToJString(env, target);
            jstring arguments = ToJString(env, pageArguments);
            CallNativeLibrary(env, "openWebPage", "(Ljava/lang/String;ZLjava/lang/String;)V", page, static_cast<jboolean>(file), arguments);
            env->DeleteLocalRef(arguments);
            env->DeleteLocalRef(page);
        });
    }
}

UiApplets::UiApplets(Rml::Context & context, UiRenderer & renderer) :
    m_context(context),
    m_renderer(renderer),
    m_browser(QueueOpenWebPage)
{
}

UiApplets::~UiApplets() = default;

UiApplets * UiApplets::Get()
{
    UiApplets * applets = nullptr;
    UiThread::Instance().Run([&applets] { applets = s_applets; });
    return applets;
}

bool UiApplets::Load()
{
    m_themeGeneration = UiThread::Instance().Files().Generation();
    m_document = m_context.LoadDocument("ui/applets.rml");
    if (m_document == nullptr)
    {
        return false;
    }
    m_document->Show();

    m_keyboard = std::make_unique<SoftwareKeyboard>(m_document->GetElementById("swkbd-layer"));
    m_miiEditor = std::make_unique<MiiEditor>(m_document->GetElementById("mii-layer"));
    m_message = std::make_unique<AppletMessage>(m_document->GetElementById("msg-layer"));

    const std::function<std::string()> capture = [this] { return CaptureBackdrop(); };
    const std::function<void(const std::string &)> release = [this](const std::string & source) { m_renderer.RemoveMemoryImage(source); };
    m_keyboard->SetBackdrop(capture, release);
    m_message->SetBackdrop(capture, release);

    const std::function<void()> wake = [this] { UiThread::Instance().Post([this] { Update(); }); };
    m_keyboard->SetWake(wake);
    m_miiEditor->SetWake(wake);
    m_message->SetWake(wake);

    s_applets = this;
    return true;
}

void UiApplets::Attach(ISystemModules & modules)
{
    modules.OperatingSystem().SetFrontendApplets(nullptr, nullptr, m_message.get(), m_miiEditor.get(), nullptr, nullptr, nullptr, m_keyboard.get(), &m_browser);
    std::lock_guard lock(m_modulesMutex);
    m_modules = &modules;
}

void UiApplets::Detach()
{
    {
        std::lock_guard lock(m_modulesMutex);
        if (m_modules == nullptr)
        {
            return;
        }
        m_modules = nullptr;
    }
    DropRequests();
}

// Guest cores can ask for an applet until the emulated system is gone: a request made after Detach must not be
// answered into freed memory.
void UiApplets::SystemFreed()
{
    DropRequests();
}

// Each forgets who to answer, after any answer in progress, and leaves the screen.
void UiApplets::DropRequests()
{
    m_keyboard->ExitKeyboard();
    m_miiEditor->Close();
    m_message->Close();
}

std::string UiApplets::CaptureBackdrop()
{
    if (m_modules == nullptr)
    {
        return {};
    }
    uint32_t pictureWidth = 0, pictureHeight = 0;
    std::vector<uint8_t> pixels = ReadGamePicture(m_modules->Video(), pictureWidth, pictureHeight);
    if (pixels.empty())
    {
        return {};
    }
    int width = static_cast<int>(pictureWidth);
    int height = static_cast<int>(pictureHeight);
    ShrinkPixels(pixels, width, height, kBackdropShrink);
    for (size_t alpha = 3; alpha < pixels.size(); alpha += 4)
    {
        pixels[alpha] = 255;
    }
    BlurPixels(pixels.data(), width, height, kAppletBackdropBlurRadius / kBackdropShrink);
    return m_renderer.AddPixelImage(std::move(pixels), width, height);
}

void UiApplets::Update()
{
    const int generation = UiThread::Instance().Files().Generation();
    if (generation != m_themeGeneration)
    {
        m_themeGeneration = generation;
        Rml::Factory::ClearStyleSheetCache();
        m_document->ReloadStyleSheet();
    }
    {
        std::lock_guard lock(m_modulesMutex);
        m_keyboard->Update(m_modules);
        m_miiEditor->Update(m_modules);
        m_message->Update(m_modules);
    }
    const bool shown = m_keyboard->Visible() || m_miiEditor->Visible() || m_message->Visible();
    if (shown != m_shown)
    {
        m_shown = shown;
        ReportShown();
    }
}

void UiApplets::Event(const std::string & name, const std::string & /*payload*/)
{
    if (name == "opened")
    {
        ReportShown();
    }
}

void UiApplets::ReportShown() const
{
    if (JNIEnv * env = GetEnvForThread())
    {
        CallNativeLibrary(env, "onAppletsShown", "(Z)V", static_cast<jboolean>(m_shown));
    }
}
