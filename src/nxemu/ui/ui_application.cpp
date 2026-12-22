#include "ui_application.h"
#include "cli_options.h"
#include "settings/ui_settings.h"
#include "ui/emulation/emulator_session.h"
#include "ui/host/shell.h"
#include "ui/host/ui_dialog_window.h"
#include "ui/host/ui_notification.h"
#include "ui/host/ui_pack.h"
#include "ui/host/ui_window.h"
#include "ui/i18n/translation.h"
#include "ui/library/game_library.h"
#include "ui/library/interface_language.h"
#include "ui/views/main_window.h"
#include "ui/views/message_dialog.h"
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <algorithm>
#include <chrono>
#include <common/json.h>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <nxemu-core/app_init.h>
#include <nxemu-core/modules/system_modules.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-core/version.h>
#include <nxemu-os/os_settings_identifiers.h>
#include <nxemu-video/video_settings_identifiers.h>
#include <string>
#include <thread>
#include <yuzu_common/crash_dump.h>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_common/logging/log.h>

namespace
{
constexpr int kInitialWidth = 1280;
constexpr int kInitialHeight = 720;
constexpr uint64_t kStillAfterMs = 250;
constexpr int kStillFrameMs = 100;

bool KeepGraphicsBusy(const UiWindow & window, EmulatorSession & session)
{
#if defined(__APPLE__)
    return session.IsRunning() && !session.IsPaused() && window.IsFullscreen() &&
           !SettingsStore::GetInstance().GetBool(NXOsSetting::UseSpeedLimit);
#else
    (void)window;
    (void)session;
    return false;
#endif
}

std::filesystem::path FindAssetDirectory()
{
    const std::filesystem::path exeDir = Common::FS::GetExeDirectory();
    for (const std::filesystem::path & packDir : {exeDir, exeDir.parent_path() / "Resources"})
    {
        std::error_code packError;
        if (std::filesystem::is_regular_file(packDir / "nxemu.lang", packError) &&
            UiPack::Open(packDir / "nxemu.lang", packDir / "ui"))
        {
            return packDir / "ui";
        }
    }
    const std::filesystem::path candidates[] = {
        exeDir / "ui",
        // macOS application bundle: Contents/MacOS/../Resources/ui
        exeDir.parent_path() / "Resources" / "ui",
        exeDir.parent_path().parent_path().parent_path() / "src" / "nxemu" / "ui" / "assets",
    };

    for (const std::filesystem::path & dir : candidates)
    {
        std::error_code error;
        if (std::filesystem::is_regular_file(dir / "main_window.rml", error))
        {
            return dir;
        }
    }
    return {};
}

struct LiveResize
{
    UiWindow & window;
    MainWindow & mainWindow;
    SDL_ThreadID thread = SDL_GetCurrentThreadID();
    bool busy = false;
};

bool SDLCALL DrawWhileResizing(void * userdata, SDL_Event * event)
{
    LiveResize & resize = *static_cast<LiveResize *>(userdata);
    UiDialogWindow * dialogWindow = resize.window.DialogWindow();
    if (SDL_GetCurrentThreadID() != resize.thread || resize.busy || event->type != SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
        (event->window.windowID != SDL_GetWindowID(resize.window.Handle()) && (dialogWindow == nullptr || !dialogWindow->Owns(*event))))
    {
        return true;
    }
    resize.busy = true;
    resize.mainWindow.HandleEvent(*event);
    resize.mainWindow.Update();
    resize.window.PaceFrame();
    resize.window.Render(resize.mainWindow.GameArea());
    resize.busy = false;
    return true;
}

class NullRenderWindow final : public IRenderWindow
{
public:
    void * RenderSurface() const override { return nullptr; }
    void * DisplayConnection() const override { return nullptr; }
    RenderWindowSystem WindowSystem() const override { return RenderWindowSystem::Default; }
    float PixelRatio() const override { return 1.0f; }
    void OnFramePresented(void *, uint32_t) override {}
};

void SetEnvVar(const char * name, const std::string & value)
{
    if (value.empty())
    {
        return;
    }
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

int RunListGames()
{
    NullRenderWindow renderWindow;
    SystemModules modules;
    modules.Setup(renderWindow);
    if (!modules.IsValid())
    {
        std::cerr << "NXEmu: required modules failed to load.\n";
        return 1;
    }

    GameLibrary library;
    library.StartScan(modules.Modules());
    std::vector<GameEntry> games;
    const auto collectBatch = [&games](std::vector<FoundGame> & batch) {
        for (FoundGame & found : batch)
        {
            const auto existing = std::find_if(games.begin(), games.end(), [&found](const GameEntry & game) {
                return game.path == found.game.path && game.programId == found.game.programId;
            });
            if (existing == games.end())
            {
                games.push_back(std::move(found.game));
            }
            else
            {
                *existing = std::move(found.game);
            }
        }
    };
    while (library.Scanning() || !library.ScanCompleted())
    {
        std::vector<FoundGame> batch;
        if (library.TakeFound(batch))
        {
            collectBatch(batch);
        }
        if (library.ScanCompleted())
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    library.StopScan();
    {
        std::vector<FoundGame> batch;
        if (library.TakeFound(batch))
        {
            collectBatch(batch);
        }
    }

    JsonValue output(JsonValueType::Array);
    for (const GameEntry & game : games)
    {
        JsonValue entry(JsonValueType::Object);
        entry["path"] = game.path;
        char programId[17];
        std::snprintf(programId, sizeof(programId), "%016llX", static_cast<unsigned long long>(game.programId));
        entry["program_id"] = std::string(programId);
        entry["title"] = game.title;
        entry["version"] = game.version;
        entry["publisher"] = game.publisher;
        entry["size"] = static_cast<uint64_t>(game.size);
        output.Append(std::move(entry));
    }
    std::cout << JsonStyledWriter().write(output);
    modules.ShutDown();
    return 0;
}

void ShowLastCrash(const UiNotification & notification)
{
    const std::filesystem::path dump = Common::TakeNewCrashDump(Common::FS::GetYuzuPath(Common::FS::YuzuPath::CrashDumpsDir));
    if (dump.empty())
    {
        return;
    }
    const std::string name = Common::FS::PathToUTF8String(dump.filename());
    LOG_INFO(Frontend, "Last crash: {}", name);
    // Translators: %1 is a file name.
    const std::string message = Tr("NXEmu crashed last time and saved the report %1.\n\nThe report stays on this computer. It can help to fix the problem if you send it with the log, but may contain personal data such as your user name.\n\nOpen its folder?", {name});
    if (notification.Query(message.c_str(), Tr("Crash Report").c_str()) == NotificationResponse::Yes)
    {
        OpenDirectory(Common::FS::PathToUTF8String(dump.parent_path()));
    }
}

int Run(UiNotification & notification, const CliOptions & options)
{
    const std::filesystem::path assetDir = FindAssetDirectory();
    if (assetDir.empty())
    {
        std::cerr << "NXEmu: the interface files are missing\n";
        return 1;
    }

    UiWindow window;
    const std::string title = std::string("NXEmu ") + VER_FILE_VERSION_STR;
    if (!window.Create(title.c_str(), kInitialWidth, kInitialHeight, assetDir,
                       SettingsStore::GetInstance().GetInt(NXVideoSetting::VulkanDevice), options.headless))
    {
        std::cerr << "NXEmu: " << window.Error() << '\n';
        if (!options.exitOnError)
        {
            notification.DisplayError(window.Error().c_str(), "NXEmu");
        }
        return 1;
    }
    LOG_INFO(Frontend, "Startup: window created");
    window.SetTheme(uiSettings.interfaceTheme);
    InterfaceLanguage::AdoptSystemLanguage();
    InterfaceLanguage::Use(InterfaceLanguage::Code(), assetDir);

    Rml::ElementDocument * startup = options.headless ? nullptr : Translation::LoadDocument(*window.Context(), assetDir / "startup.rml");
    if (startup != nullptr)
    {
        startup->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
        window.Context()->Update();
        window.Render(nullptr);
        LOG_INFO(Frontend, "Startup: startup screen shown");
    }

    EmulatorSession session(window, notification, window.Handle());
    if (!session.Initialise())
    {
        std::cerr << "NXEmu: required modules failed to load.\n";
        if (!options.exitOnError)
        {
            notification.DisplayError("Required modules failed to load.", "NXEmu");
        }
        return 1;
    }
    LOG_INFO(Frontend, "Startup: modules ready");
    if (startup != nullptr)
    {
        startup->Close();
    }
    const auto closesMainWindow = [&window](const SDL_Event & event) {
        return event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window.Handle());
    };
    GameLibrary library;
    MainWindow mainWindow(window, session, library, assetDir);
    MainWindow::LaunchOptions launchOptions;
    launchOptions.fullscreenOverride = options.fullscreen;
    launchOptions.exitOnStop = options.exitOnStop;
    launchOptions.exitOnError = options.exitOnError;
    launchOptions.noConfirmStop = options.noConfirmStop;
    launchOptions.headless = options.headless;
    mainWindow.SetLaunchOptions(launchOptions);
    if (!mainWindow.Create())
    {
        std::cerr << "NXEmu: unable to load the main window document\n";
        return 1;
    }
    LOG_INFO(Frontend, "Startup: main window created");

    LiveResize liveResize{window, mainWindow};
    notification.SetPresenter([&](bool question, const std::string & title, const std::string & text) {
        if (options.headless || (!question && options.exitOnError))
        {
            std::cerr << "NXEmu: " << text << '\n';
            return NotificationResponse::No;
        }
        const bool wasBusy = liveResize.busy;
        liveResize.busy = true;
        mainWindow.RevealMouseCursor();
        // The main window takes no input while the dialog window is open.
        MessageDialog dialog(window.FrontContext(), assetDir, question, title, text);
        UiDialogWindow * dialogWindow = window.DialogWindow();
        dialog.Show();
        SDL_Event deferred{};
        bool quitting = false;
        while (dialog.IsVisible())
        {
            SDL_Event event;
            while (SDL_PollEvent(&event))
            {
                if (event.type == SDL_EVENT_QUIT || closesMainWindow(event))
                {
                    deferred = event;
                    quitting = true;
                    dialog.Dismiss();
                    break;
                }
                if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                {
                    dialog.Dismiss();
                    continue;
                }
                window.HandleEvent(event);
            }
            dialog.Update();
            window.SyncNativeState();
            window.Context()->Update();
            if (dialogWindow != nullptr)
            {
                dialogWindow->Update();
            }
            window.PaceFrame();
            if (!window.Render(mainWindow.GameArea()) && !question)
            {
                // The dialog cannot be seen, such as after the GPU stopped responding.
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title.c_str(), text.c_str(), window.Handle());
                dialog.Dismiss();
            }
        }
        mainWindow.RevealMouseCursor();
        liveResize.busy = wasBusy;
        if (quitting)
        {
            SDL_PushEvent(&deferred);
        }
        return dialog.Response();
    });
    SDL_AddEventWatch(&DrawWhileResizing, &liveResize);

    if (!options.gamePath.empty())
    {
        mainWindow.OpenGame(options.gamePath, options.programIndex.value_or(0));
    }

    uint64_t lastChange = SDL_GetTicks();
    uint64_t lastRender = 0;
    while (!mainWindow.QuitRequested())
    {
        // Input polling keeps its normal cadence while a game runs, even
        // when the interface image can be reused for several game frames.
        window.PaceFrame();
        SDL_Event event;
        bool changed = false;
        bool pending = !session.IsRunning() && SDL_GetTicks() - lastChange >= kStillAfterMs ? SDL_WaitEventTimeout(&event, kStillFrameMs) != 0 : SDL_PollEvent(&event) != 0;
        for (; pending; pending = SDL_PollEvent(&event) != 0)
        {
            liveResize.busy = true;
            changed = true;
            if (event.type == SDL_EVENT_QUIT || closesMainWindow(event))
            {
                mainWindow.RequestQuit();
            }
            else
            {
                mainWindow.HandleEvent(event);
            }
            liveResize.busy = false;
        }
        liveResize.busy = true;
        window.SyncNativeState();
        mainWindow.Update();
        const uint64_t now = SDL_GetTicks();
        if (changed || !mainWindow.Still())
        {
            lastChange = now;
        }
        if (now - lastChange < kStillAfterMs || now - lastRender >= kStillFrameMs || KeepGraphicsBusy(window, session))
        {
            const bool firstFrame = window.Render(mainWindow.GameArea()) && lastRender == 0;
            lastRender = SDL_GetTicks();
            if (firstFrame)
            {
                LOG_INFO(Frontend, "Startup: first frame shown");
                // Not over a game, nor for a frontend that starts one.
                if (!options.headless && !options.exitOnError && options.gamePath.empty())
                {
                    ShowLastCrash(notification);
                }
            }
        }
        liveResize.busy = false;
    }
    SDL_RemoveEventWatch(&DrawWhileResizing, &liveResize);
    notification.SetPresenter({});
    // The game may still be running and calling the applets the main window hosts: end it first.
    session.ShutDown();
    return mainWindow.HadSessionError() ? 1 : 0;
}
} // namespace

bool StartupChecks(const char * arg0, bool * has_broken_vulkan, bool perform_vulkan_check);

bool probeGraphics(const char * executable)
{
    bool brokenVulkan = false;
    StartupChecks(executable, &brokenVulkan, true);
    return !brokenVulkan;
}

int RunUiApplication(int argc, char ** argv, const CliOptions & options)
{
    UiNotification notification;
    SetNotification(&notification);

    SetEnvVar("NXEMU_IMPORT_NXSHADER", options.nxshaderImport);
    SetEnvVar("NXEMU_SHADER_GAME_ROOT", options.nxshaderGameRoot);
    SetEnvVar("NXEMU_NXSHADER_RECORD", options.nxshaderRecord);

    if (options.listGames)
    {
        const int result = RunListGames();
        SetNotification(nullptr);
        return result;
    }

    Common::PrepareCrashDumps(Common::FS::GetYuzuPath(Common::FS::YuzuPath::CrashDumpsDir), VER_FILE_VERSION_STR);
    int result = 1;
    LOG_INFO(Frontend, "Startup: checking Vulkan");
    if (argc > 0 && uiSettings.performVulkanCheck && !probeGraphics(argv[0]))
    {
        const char * message = "Vulkan could not be initialised. Update the graphics driver and try again.";
        std::cerr << "NXEmu: " << message << '\n';
        if (!options.exitOnError)
        {
            notification.DisplayError(message, "NXEmu");
        }
    }
    else
    {
        LOG_INFO(Frontend, "Startup: Vulkan checked");
        result = Run(notification, options);
    }
    SetNotification(nullptr);
    return result;
}
