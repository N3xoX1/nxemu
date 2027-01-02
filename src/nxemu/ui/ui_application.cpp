#include "ui_application.h"
#include "cli_options.h"
#include "settings/ui_settings.h"
#include "ui/emulation/emulator_session.h"
#include "ui/host/shell.h"
#include "ui/host/startup_guard.h"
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
#include <ctime>
#include <iostream>
#include <module_common/log.h>
#include <nxemu-core/app_init.h>
#include <nxemu-core/crash_dump.h>
#include <nxemu-core/logging/backend.h>
#include <nxemu-core/modules/system_modules.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-core/version.h>
#include <nxemu-os/os_settings_identifiers.h>
#include <string>
#include <thread>
#include <yuzu_common/fs/fs_paths.h>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>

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
    float RefreshRate() const override { return 0.0f; }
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

// The capture code is always compiled, so that a build without the option still checks it.
#ifdef NXEMU_GPU_CAPTURE_UI
constexpr bool GpuCaptureUi = true;
#else
constexpr bool GpuCaptureUi = false;
#endif

// Reserve a private directory per app launch. Startup probes and game restarts
// load the video module again, so the recorder also protects completed files.
std::filesystem::path ArmGpuCapture()
{
    const char * home = SDL_GetUserFolder(SDL_FOLDER_HOME);
    if (!home) return {};
    const std::filesystem::path parent = std::filesystem::u8path(home) / "NxEmu Captures GPU";
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) return {};
    const std::time_t now = std::time(nullptr);
    char stamp[32]{};
    const std::tm* local = std::localtime(&now);
    if (!local || !std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", local)) return {};
    for (unsigned i = 0; i < 100; ++i)
    {
        const std::filesystem::path dir = parent / (stamp + (i ? "-" + std::to_string(i) : std::string{}));
        if (!std::filesystem::create_directory(dir, ec))
        {
            if (ec) break;
            continue;
        }
#ifndef _WIN32
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all, ec);
        if (ec) return {};
#endif
        const std::filesystem::path capture = dir / "capture.nxgcap";
        SetEnvVar("NXEMU_GPU_CAPTURE", Common::FS::PathToUTF8String(capture));
        SetEnvVar("NXEMU_GPU_CAPTURE_START", "interactive");
        if (!std::getenv("NXEMU_GPU_CAPTURE_FRAMES")) SetEnvVar("NXEMU_GPU_CAPTURE_FRAMES", "6");
        return capture;
    }
    return {};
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

// The window needs the GPU before the video module is loaded. Until then the settings store does not
// know NXVideoSetting::VulkanDevice and reports 0, so read the saved value.
int32_t SavedVulkanDevice()
{
    const JsonValue settings = SettingsStore::GetInstance().GetSettings("nxemu-video");
    const JsonValue * video = settings.isObject() ? settings.Find("video") : nullptr;
    const JsonValue * device = video != nullptr && video->isObject() ? video->Find("vulkan_device") : nullptr;
    return device != nullptr && device->isInt() ? static_cast<int32_t>(device->asInt64()) : 0;
}

int Run(UiNotification & notification, const CliOptions & options, StartupGuard & startupGuard)
{
    const std::filesystem::path assetDir = FindAssetDirectory();
    if (assetDir.empty())
    {
        std::cerr << "NXEmu: the interface files are missing\n";
        return 1;
    }

    UiWindow window;
    const std::string title = std::string("NXEmu ") + VER_FILE_VERSION_STR;
    if (!window.Create(title.c_str(), kInitialWidth, kInitialHeight, assetDir, SavedVulkanDevice(), options.headless, startupGuard.PreviousFailed()))
    {
        LOG_ERROR(Frontend, "Startup: no window: {}", window.Error());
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

    MainWindow::LaunchOptions launchOptions;
    // Keep explicit boot/frame captures and automated runs untouched.
    if (GpuCaptureUi && !std::getenv("NXEMU_GPU_CAPTURE"))
    {
        launchOptions.gpuCapture = ArmGpuCapture();
        if (launchOptions.gpuCapture.empty())
        {
            notification.DisplayError(Tr("Cannot create the GPU capture directory in your home folder.").c_str(), "NXEmu");
            return 1;
        }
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
    launchOptions.fullscreenOverride = options.fullscreen;
    launchOptions.exitOnStop = options.exitOnStop;
    launchOptions.exitOnError = options.exitOnError;
    launchOptions.noConfirmStop = options.noConfirmStop;
    launchOptions.headless = options.headless;
    launchOptions.stopAfterReplay = options.stopAfterReplay;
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
        InputMovie movie;
        if (!options.recordInputs.empty())
        {
            movie = {InputMovieMode::Record, options.recordInputs};
        }
        else if (!options.replayInputs.empty())
        {
            movie = {InputMovieMode::Play, options.replayInputs};
        }
        mainWindow.OpenGame(options.gamePath, options.programIndex.value_or(0), std::move(movie));
    }

    uint64_t lastChange = SDL_GetTicks();
    uint64_t lastRender = 0;
    while (!mainWindow.QuitRequested())
    {
        SDL_Event event;
        bool changed = false;
        const auto handleEvent = [&] {
            liveResize.busy = true;
            const bool isControllerMotion =
                event.type == SDL_EVENT_JOYSTICK_AXIS_MOTION ||
                event.type == SDL_EVENT_JOYSTICK_BALL_MOTION ||
                event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION ||
                event.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
            if (!isControllerMotion || !session.IsRunning())
            {
                changed = true;
            }
            if (event.type == SDL_EVENT_QUIT || closesMainWindow(event))
            {
                mainWindow.RequestQuit();
            }
            else
            {
                mainWindow.HandleEvent(event);
            }
            liveResize.busy = false;
        };
        // The interface is drawn at the pace of the display, but the keys and the controllers
        // reach the game as soon as they come.
        bool pumped = false;
        for (int delay = window.FrameDelay(); delay > 0 && !mainWindow.QuitRequested(); delay = window.FrameDelay())
        {
            const bool woke = window.WaitEvents(delay);
            if (woke || SDL_HasJoystick())
            {
                pumped = true;
                while (SDL_PollEvent(&event))
                {
                    handleEvent();
                }
            }
        }
        window.MarkFrame();
        // Nothing to draw soon, unless an event has just come
        const bool still = !changed && !session.IsRunning() && SDL_GetTicks() - lastChange >= kStillAfterMs;
        if (!pumped || still)
        {
            bool pending = still ? SDL_WaitEventTimeout(&event, kStillFrameMs) != 0 : SDL_PollEvent(&event) != 0;
            for (; pending; pending = SDL_PollEvent(&event) != 0)
            {
                handleEvent();
            }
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
            const bool shown = window.Render(mainWindow.GameArea());
            const bool firstRender = lastRender == 0;
            lastRender = SDL_GetTicks();
            if (firstRender)
            {
                LOG_INFO(Frontend, "Startup: first frame {}", shown ? "shown" : "not shown");
                startupGuard.Completed();
                if (!session.IsLaunching())
                {
                    Common::Log::SetFlushEachEntry(false);
                }
                // Not over a game, nor for a frontend that starts one.
                if (shown && !options.headless && !options.exitOnError && options.gamePath.empty())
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
    if (!launchOptions.gpuCapture.empty())
    {
        // Only succeeds when the recorder left the session directory empty.
        std::error_code ec;
        std::filesystem::remove(launchOptions.gpuCapture.parent_path(), ec);
    }
    startupGuard.Completed();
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

// The layers that AMD and NVIDIA install to pick a GPU for the application. With both, the list of
// GPUs can hold a null one, which crashes the Vulkan loader. NXEmu has its own GPU setting.
void DisableGpuSwitchingLayers()
{
#ifdef _WIN32
    for (const char * name : {"DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1", "DISABLE_LAYER_NV_OPTIMUS_1"})
    {
        if (std::getenv(name) == nullptr)
        {
            SetEnvVar(name, "1");
        }
    }
#endif
}

// Returns after the user has read where the log of the failed start is.
void ReportFailedStart()
{
    const std::filesystem::path & logs = Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir);
    const std::string directory = Common::FS::PathToUTF8String(logs);
    std::string message = "NXEmu did not finish starting last time. It now tries again with other Vulkan settings.\n\n"
                          "If it closes again, please send the files " LOG_FILE " and " LOG_FILE ".old.txt from this folder:\n" +
                          directory;
    // Taken here, so that ShowLastCrash does not report the same crash again.
    const std::filesystem::path dump = Common::TakeNewCrashDump(Common::FS::GetYuzuPath(Common::FS::YuzuPath::CrashDumpsDir));
    if (!dump.empty())
    {
        message += "\n\nThis crash report can help too, but may contain personal data such as your user name:\n" + Common::FS::PathToUTF8String(dump);
    }
    // There is no window yet, and a UiNotification answers no without one.
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Start NXEmu"},
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Open folder"},
    };
    const SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING, nullptr, "NXEmu", message.c_str(), static_cast<int>(std::size(buttons)), buttons, nullptr};
    int button = 0;
    if (SDL_ShowMessageBox(&box, &button) && button == 1)
    {
        OpenDirectory(directory);
    }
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
    // Until the first frame: a graphics driver that crashes takes the unwritten messages with it.
    Common::Log::SetFlushEachEntry(true);
    DisableGpuSwitchingLayers();
    StartupGuard startupGuard(Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir) / "startup_state.txt", VER_FILE_VERSION_STR);
    startupGuard.Begin();
    if (startupGuard.LayersOff() && std::getenv("VK_LOADER_LAYERS_DISABLE") == nullptr)
    {
        SetEnvVar("VK_LOADER_LAYERS_DISABLE", "~implicit~");
    }
    LOG_INFO(Frontend, "Startup: {}, implicit Vulkan layers {}", startupGuard.PreviousFailed() ? "the previous start failed" : "normal",
             startupGuard.LayersOff() ? "off" : "on");
    if (startupGuard.PreviousFailed() && !options.exitOnError && !options.headless)
    {
        ReportFailedStart();
    }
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
        result = Run(notification, options, startupGuard);
    }
    SetNotification(nullptr);
    return result;
}
