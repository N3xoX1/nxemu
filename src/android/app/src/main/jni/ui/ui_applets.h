#pragma once

#include "ui_view.h"

#include <memory>
#include <mutex>
#include <nxemu/ui/applets/system_browser.h>

class AppletMessage;
class MiiEditor;
class SoftwareKeyboard;
class UiRenderer;
nxinterface ISystemModules;
namespace Rml
{
class Context;
class ElementDocument;
}

// Hosts the applets shared with the desktop (src/nxemu/ui/applets). Never destroyed, as the emulated system keeps
// pointers to them: the activity only lends them a surface while one is shown.
class UiApplets final : public UiView
{
public:
    UiApplets(Rml::Context & context, UiRenderer & renderer);
    ~UiApplets();

    // nullptr without an interface. Waits for the UI thread: not for a caller that holds a lock it takes.
    static UiApplets * Get();

    // Around the life of the emulated system, on the thread that loads and frees it: Detach before freeing it,
    // SystemFreed once it is gone.
    void Attach(ISystemModules & modules);
    void Detach();
    void SystemFreed();

    // UiView
    bool Load() override;
    void Update() override;
    bool Animating() const override { return m_shown; }
    void Event(const std::string & name, const std::string & payload) override;

private:
    UiApplets(const UiApplets &) = delete;
    UiApplets & operator=(const UiApplets &) = delete;

    void DropRequests();
    std::string CaptureBackdrop();
    void ReportShown() const;

    Rml::Context & m_context;
    UiRenderer & m_renderer;
    Rml::ElementDocument * m_document = nullptr;
    int m_themeGeneration = 0;
    bool m_shown = false;

    std::unique_ptr<SoftwareKeyboard> m_keyboard;
    std::unique_ptr<MiiEditor> m_miiEditor;
    std::unique_ptr<AppletMessage> m_message;
    SystemBrowser m_browser;

    // Held while the applets use the modules, so Detach returns once they no longer do.
    std::mutex m_modulesMutex;
    ISystemModules * m_modules = nullptr;
};
