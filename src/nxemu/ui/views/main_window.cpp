#include "main_window.h"
#include <nxemu/ui/i18n/translation.h>
#include "module_common/log.h"
#include "resolution_scales.h"
#include "rml_events.h"
#include "scaling_filters.h"
#include <RmlUi/Core.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <optional>
#include <common/path.h>
#include <common/stb.h>
#include <common/std_string.h>
#include <nxemu-core/notification.h>
#include <nxemu-core/settings/accuracy_settings.h>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-core/version.h>
#include <nxemu-module-spec/audio.h>
#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include <nxemu-module-spec/video.h>
#include <nxemu-os/os_settings_identifiers.h>
#include <nxemu-os/os_types.h>
#include <nxemu-video/video_settings_identifiers.h>
#include <nxemu/settings/ui_identifiers.h>
#include <nxemu/settings/ui_settings.h>
#include <nxemu/ui/host/shell.h>
#include <nxemu/ui/host/ui_dialog_window.h>
#include <nxemu/ui/host/ui_renderer.h>
#include <nxemu/ui/host/ui_window.h>
#include <nxemu/ui/library/game_cache.h>
#include <nxemu/ui/library/firmware_avatars.h>
#include <nxemu/ui/library/game_details.h>
#include <nxemu/ui/library/interface_language.h>
#include <nxemu/ui/library/rom_properties.h>
#include <nxemu/ui/platform/file_dialogs.h>
#include <string_view>
#include <tuple>
#include <yuzu_common/fs/filesystem_interfaces.h>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_common/fs/fs.h>
#include <yuzu_video_core/shader_profile_location.h>

namespace
{
const GameEntry * FindLibraryGame(const std::vector<GameEntry> & games, const std::string & path)
{
    auto game = std::find_if(games.begin(), games.end(), [&path](const GameEntry & entry) { return entry.path == path; });
    if (game == games.end())
    {
        const std::string normalized = Common::FS::NormalizeLocalPath(path);
        game = std::find_if(games.begin(), games.end(), [&normalized](const GameEntry & entry) {
            return Common::FS::NormalizeLocalPath(entry.path) == normalized;
        });
    }
    return game != games.end() ? &*game : nullptr;
}

const char* PresentationModeLabel(VideoPresentationMode mode) {
    switch (mode) {
    case VideoPresentationMode::Upscaling: return TrMark("Upscaling");
    case VideoPresentationMode::Downscaling: return TrMark("Downscaling");
    case VideoPresentationMode::Native: return "1:1";
    default: return "";
    }
}
const char* PresentationModeSymbol(VideoPresentationMode mode) {
    switch (mode) {
    case VideoPresentationMode::Upscaling: return "↑";
    case VideoPresentationMode::Downscaling: return "↓";
    case VideoPresentationMode::Native: return "1:1";
    default: return "";
    }
}
std::string ShortScalingFilterLabel(ScalingFilter filter) {
    switch (filter) {
    case ScalingFilter::NearestNeighbor:
    case ScalingFilter::CasNearest: return Tr("Nearest");
    case ScalingFilter::CasBilinear: filter = ScalingFilter::Bilinear; break;
    case ScalingFilter::CasCatmullRom: filter = ScalingFilter::CatmullRom; break;
    case ScalingFilter::CatmullRomFast:
    case ScalingFilter::CasCatmullRomFast: return Tr("Catmull fast");
    case ScalingFilter::Gaussian: return Tr("Gaussian");
    case ScalingFilter::Area: return Tr("Area");
    default: break;
    }
    if (const auto* choice = FindScalingFilter(static_cast<int>(filter))) return Tr(choice->label);
    return {};
}

std::string PresentationFilterBadge(const VideoPresentationState& state) {
    std::string badge = PresentationModeSymbol(state.mode);
    if (state.mode == VideoPresentationMode::Upscaling || state.mode == VideoPresentationMode::Downscaling) {
        const auto filter = ShortScalingFilterLabel(state.filter);
        if (!filter.empty()) badge += " " + filter;
    }
    return badge;
}

VideoPresentationState CurrentPresentationState(EmulatorSession & session, const RunningGameSettings & settings)
{
    VideoPresentationState state = session.IsValid() && session.IsRunning()
        ? session.Modules().Video().GetPresentationState() : VideoPresentationState{};
    if (state.mode != VideoPresentationMode::Unknown)
    {
        // GetPresentationState() reflects the last presented frame, so immediately after
        // switching profiles or filters in the menu its filter can still be the previous one.
        // Resolve the active filter for the reported scaling mode directly from settings.
        state.filter = PresentationFilterForMode(
            state.mode,
            static_cast<ScalingFilter>(settings.GetInt(NXVideoSetting::GameScalingFilter)),
            settings.GetInt(NXVideoSetting::DownscalingFilter));
    }
    return state;
}

constexpr const char * kDiscordUrl = "https://discord.gg/hEa4hNyFWU";
constexpr const char * kReportUrl = "https://report.nxemu.com/";
constexpr float kNarrowWidth = 800.0f;
constexpr float kCompactWidth = 560.0f;
constexpr uint64_t kVersionCopiedMs = 1500;
constexpr uint64_t kStatusIntervalMs = 1000;
constexpr uint64_t kAudioSwitchMs = 250;
constexpr int kGameIconMin = 96;
constexpr int kGameIconMax = 240;
constexpr int kGameIconSteps[] = {108, 146, 176, 216};
constexpr int kGameIconStepCount = static_cast<int>(sizeof(kGameIconSteps) / sizeof(kGameIconSteps[0]));
constexpr int kCardGap = 16; // between cards, and 10 between the smallest: see the style sheet
constexpr int kSmallCardGap = 10;
constexpr int kCardBorder = 2;           // .rom-card's, on each side
constexpr size_t kUnmeasuredRows = 3;    // rows of games shown before the height of one is known
constexpr size_t kIconsPerFrame = 2;     // pictures decoded in one frame, each taking a millisecond or two
constexpr size_t kMaxLoadedIcons = 256;  // pictures kept as textures, unless more are on screen at once
constexpr size_t kMinMarginRows = 2;     // rows kept ready beyond those in sight, each way
constexpr int kCoverTitleDelayMs = 1200; // a cover names its game to a mouse that stays
constexpr int kScrollbarWidth = 12;
constexpr uint64_t kIconSizeSaveDelayMs = 400;
constexpr int kFilterSharpnessRange = 1;
constexpr int kCasSharpnessRange = 5;
constexpr float kScanStepShare = 0.85f;
constexpr float kScanEaseSeconds = 0.7f;
constexpr uint64_t kScanIndicatorDelayMs = 250;
constexpr uint64_t kGameHintMs = 4000;
constexpr uint64_t kMouseHideMs = 2500;

const char * const kGameSorts[] = {TrMark("Name"), TrMark("Publisher"), TrMark("Recent"), TrMark("Play time"), TrMark("Size")};
constexpr int kGameSortCount = static_cast<int>(sizeof(kGameSorts) / sizeof(kGameSorts[0]));
constexpr int kSortByName = 0;
constexpr int kSortByPublisher = 1;
constexpr int kSortByRecentlyPlayed = 2;
constexpr int kSortByPlayTime = 3;
constexpr int kSortBySize = 4;
constexpr int kOfferedSorts[] = {kSortByName, kSortByPublisher, kSortByRecentlyPlayed, kSortByPlayTime, kSortBySize};

struct ListColumn
{
    const char * hiddenClass;
    float minWidth;
};
constexpr ListColumn kOptionalListColumns[] = {
    {"hide-size", 930.0f}, {"hide-last", 820.0f}, {"hide-publisher", 700.0f}, {"hide-format", 560.0f},
    {"hide-number", 480.0f}, {"hide-version", 410.0f}, {"hide-play-label", 400.0f},
};

int GameIconSize()
{
    return std::clamp(static_cast<int>(uiSettings.gameIconSize), kGameIconMin, kGameIconMax);
}


bool IsDocked()
{
    return RunningGameSettings().GetInt(NXOsSetting::GameDockedMode) == static_cast<int32_t>(DockedMode::Docked);
}

int ResolutionScale()
{
    const int scale = RunningGameSettings().GetInt(NXVideoSetting::GameResolutionSetup);
    return scale >= 0 && scale < kResolutionScaleCount ? scale : static_cast<int>(ResolutionSetup::Res1X);
}

int GameSort()
{
    const int sort = uiSettings.gameSort;
    return std::find(std::begin(kOfferedSorts), std::end(kOfferedSorts), sort) != std::end(kOfferedSorts) ? sort : kSortByName;
}

std::string FileFormat(const std::string & utf8Path)
{
    std::string extension = Common::FS::PathToUTF8String(std::filesystem::path{Common::FS::ToU8String(utf8Path)}.extension());
    extension.erase(0, extension.find_first_not_of('.'));
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
    return extension;
}

std::string FileSize(uint64_t bytes)
{
    if (bytes == 0)
    {
        return {};
    }
    constexpr double kMegabyte = 1024.0 * 1024.0;
    constexpr double kGigabyte = kMegabyte * 1024.0;
    return bytes >= kGigabyte ? Tr("%1 GB", {stdstr_f("%.2f", bytes / kGigabyte)}) : Tr("%1 MB", {stdstr_f("%.0f", bytes / kMegabyte)});
}

int GameIconStep(int size)
{
    int step = 1;
    while (step < kGameIconStepCount && size >= (kGameIconSteps[step - 1] + kGameIconSteps[step]) / 2)
    {
        step++;
    }
    return step;
}

// The Latin letter a character is written with, in lower case, or null to keep it: é, É and
// e search alike. U+00C0 to U+017F.
const char * BaseLetter(uint32_t code)
{
    static const char * const kLatin1[64] = {
        "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",
        "d", "n", "o", "o", "o", "o", "o", nullptr, "o", "u", "u", "u", "u", "y", "th", "ss",
        "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",
        "d", "n", "o", "o", "o", "o", "o", nullptr, "o", "u", "u", "u", "u", "y", "th", "y",
    };
    static const struct
    {
        uint32_t last;
        const char * letter;
    } kExtendedA[] = {
        {0x105, "a"}, {0x10D, "c"}, {0x111, "d"}, {0x11B, "e"}, {0x123, "g"}, {0x127, "h"}, {0x131, "i"}, {0x133, "ij"},
        {0x135, "j"}, {0x138, "k"}, {0x142, "l"}, {0x14B, "n"}, {0x151, "o"}, {0x153, "oe"}, {0x159, "r"}, {0x161, "s"},
        {0x167, "t"}, {0x173, "u"}, {0x175, "w"}, {0x178, "y"}, {0x17E, "z"}, {0x17F, "s"},
    };
    if (code >= 0xC0 && code < 0x100)
    {
        return kLatin1[code - 0xC0];
    }
    if (code >= 0x100 && code <= 0x17F)
    {
        for (const auto & range : kExtendedA)
        {
            if (code <= range.last)
            {
                return range.letter;
            }
        }
    }
    return nullptr;
}

// Lower case without accents, to compare names as a reader does.
std::string Folded(const std::string & text)
{
    std::string result;
    result.reserve(text.size());
    for (size_t i = 0; i < text.size();)
    {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80)
        {
            result += static_cast<char>(std::tolower(lead));
            i++;
            continue;
        }
        // Two-byte UTF-8 holds every letter folded here; anything else is kept as it is.
        if ((lead & 0xE0) == 0xC0 && i + 1 < text.size() && (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80)
        {
            const uint32_t code = ((lead & 0x1Fu) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3Fu);
            if (code >= 0x0300 && code <= 0x036F)
            {
                i += 2;
                continue;
            }
            if (const char * letter = BaseLetter(code))
            {
                result += letter;
                i += 2;
                continue;
            }
        }
        result += text[i];
        i++;
    }
    return result;
}

std::string FileName(const std::string & utf8Path)
{
    return Common::FS::PathToUTF8String(std::filesystem::path{Common::FS::ToU8String(utf8Path)}.filename());
}

// Unlocked keeps the VSync mode, so a game that uses delta time runs smoother
// at the display rate; uncapped ignores VSync too, to see how fast it can go.
enum class SpeedMode
{
    Limited,
    Unlocked,
    Uncapped,
};

SpeedMode CurrentSpeedMode()
{
    const SettingsStore & settings = SettingsStore::GetInstance();
    if (settings.GetBool(NXOsSetting::UseSpeedLimit))
    {
        return SpeedMode::Limited;
    }
    return settings.GetBool(NXOsSetting::UncappedPresent) ? SpeedMode::Uncapped : SpeedMode::Unlocked;
}

void SetSpeedMode(SpeedMode mode)
{
    SettingsStore & settings = SettingsStore::GetInstance();
    settings.SetBool(NXOsSetting::UncappedPresent, mode == SpeedMode::Uncapped);
    settings.SetBool(NXOsSetting::UseSpeedLimit, mode == SpeedMode::Limited);
}

// The grid keeps padding on its left for the ring of the selected card: the cards only have
// what is left of its width.
float GridPadding(Rml::Element * grid)
{
    return grid->GetBox().GetEdge(Rml::BoxArea::Padding, Rml::BoxEdge::Left);
}
} // namespace

const MainWindow::HotkeyAction MainWindow::kHotkeyActions[] = {
    {HotkeyId::LoadFile, Action::LoadFile},
    {HotkeyId::Settings, Action::OpenSettings},
    {HotkeyId::Controllers, Action::ConfigureControllers},
    {HotkeyId::Exit, Action::Exit},
    {HotkeyId::Fullscreen, Action::ToggleFullscreen},
    {HotkeyId::ExitFullscreen, Action::ExitFullscreen},
    {HotkeyId::HideUi, Action::ToggleHideUi},
    {HotkeyId::Performance, Action::TogglePerformance},
    {HotkeyId::PauseOrContinue, Action::PauseOrContinue},
    {HotkeyId::Stop, Action::Stop},
    {HotkeyId::DockedMode, Action::ToggleDockedMode},
    {HotkeyId::SpeedLimit, Action::ToggleSpeedLimit},
};

MainWindow::MainWindow(UiWindow & window, EmulatorSession & session, GameLibrary & library, std::filesystem::path assetDir) :
    m_window(window),
    m_session(session),
    m_library(library),
    m_assetDir(std::move(assetDir)),
    m_settingsContext(session),
    m_playTime(Common::FS::GetYuzuPath(Common::FS::YuzuPath::PlayTimeDir) / "play_time.json"),
    m_hotkeyRevision(Hotkeys::Revision())
{
    m_session.SetListener(this);
}

MainWindow::~MainWindow()
{
    if(m_shaderProfileDialog)m_shaderProfileDialog->CancelAndWait();
    SettingsStore::GetInstance().UnregisterCallback(NXUISetting::EnableDiscordPresence, DiscordSettingChanged, this);
    m_session.SetListener(nullptr);
    m_session.SetAppletHosts(nullptr, nullptr, nullptr);
    m_session.SetWebBrowser(nullptr);
    SaveIconSize();
    m_window.DetachVideo();
}

bool MainWindow::Create()
{
    m_interfaceLanguage = InterfaceLanguage::Code();
    m_document = Translation::LoadDocument(*m_window.Context(), m_assetDir / "main_window.rml");
    if (m_document == nullptr)
    {
        return false;
    }
    m_menuBar = std::make_unique<MenuBar>(
        m_document->GetElementById("menu-bar"), [this](int id) { Post(static_cast<Action>(id)); }, [this](int id, int value) { SetMenuRange(id, value); });
    m_gameMenu = std::make_unique<PopupMenu>(
        m_document->GetElementById("popup-menu"), [this](int id) { Post(static_cast<Action>(id)); }, [this](int id, int value) { SetMenuRange(id, value); });
    m_shaderProfileDialog=std::make_unique<ShaderProfileDialog>(m_window,m_assetDir);
    m_shaderImportDialog = std::make_unique<ShaderImportDialog>(m_window, m_session, m_assetDir);
    m_loadingScreen = std::make_unique<LoadingScreen>(m_document->GetElementById("loading-panel"), m_window.Renderer());
    const OpenSettingsPage openPage = [this](SettingsPage page) { return ShowSettingsPage(page); };
    m_aboutDialog = std::make_unique<AboutDialog>(m_window, m_session, m_assetDir);
    m_firmwareDialog = std::make_unique<FirmwareDialog>(m_window, m_session.Modules().Systemloader(), m_assetDir,
                                                        FirmwareDialog::Host{
                                                            [this] {
                                                                if (m_library.Scanning())
                                                                {
                                                                    m_library.StopScan();
                                                                    m_rescanGames = true;
                                                                }
                                                            },
                                                            [this] {
                                                                FirmwareAvatars::Forget();
                                                                RefreshFirmwareVersion();
                                                            },
                                                        });
    m_tooltip = std::make_unique<Tooltip>(m_window.Context(), m_assetDir);
    m_performance = std::make_unique<PerformanceOverlay>(m_document->GetElementById("performance"));
    m_softwareKeyboard = std::make_unique<SoftwareKeyboard>(m_document->GetElementById("swkbd-layer"));
    const std::function<std::string()> captureBackdrop = [this]() -> std::string {
        if (!m_session.IsValid() || !m_session.IsRunning())
        {
            return {};
        }
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> pixels = ReadGamePicture(m_session.Modules().Video(), width, height);
        return m_window.Renderer().AddPixelImage(std::move(pixels), width, height, kAppletBackdropBlurRadius);
    };
    const std::function<void(const std::string &)> releaseBackdrop = [this](const std::string & source) { m_window.Renderer().RemoveMemoryImage(source); };
    m_softwareKeyboard->SetBackdrop(captureBackdrop, releaseBackdrop);
    m_softwareKeyboard->SetHostTextInput([](bool on) {
        SDL_Window * window = SDL_GetKeyboardFocus();
        if (window == nullptr)
        {
            return false;
        }
        on ? SDL_StartTextInput(window) : SDL_StopTextInput(window);
        return true;
    });
    m_miiEditor = std::make_unique<MiiEditor>(m_document->GetElementById("mii-layer"));
    m_appletMessage = std::make_unique<AppletMessage>(m_document->GetElementById("msg-layer"));
    m_appletMessage->SetBackdrop(captureBackdrop, releaseBackdrop);
    // Without a window nobody can answer them: the core's own applets reply by themselves.
    if (!m_launchOptions.headless)
    {
        m_session.SetAppletHosts(m_softwareKeyboard.get(), m_miiEditor.get(), m_appletMessage.get());
        m_session.SetWebBrowser(&m_systemBrowser);
    }
    m_detailsPanel = std::make_unique<GameDetailsPanel>(
        m_document->GetElementById("games-details"),
        [this](size_t index) { Post(static_cast<Action>(static_cast<int>(Action::AddOnFirst) + static_cast<int>(index))); },
        [this](size_t index, const std::string & name, const std::string & value) {
            m_pendingAddOnParams.push_back({index, name, value});
            Post(Action::SetAddOnParams);
        },
        [this](size_t index) { InstallFromNxdb(index); },
        [this] {
            if (const GameEntry * game = SelectedGame(); game != nullptr && game->programId != 0)
            {
                m_modsDialog->OpenForGame(game->programId, game->title);
            }
            else
            {
                m_modsDialog->OpenCollection();
            }
        });
    m_modsDialog = std::make_unique<ModsDialog>(
        m_window, m_assetDir,
        ModsDialog::Host{
            [this](uint64_t filterProgramId) { return BuildModsSnapshot(filterProgramId); },
            [this](uint64_t programId, const std::string & name, bool external) {
                if (!m_session.IsRunning())
                {
                    m_nxdb.Install(programId, name, external);
                }
            },
            [this](uint64_t programId, const std::string & name) { m_nxdb.Cancel(programId, name); },
            [this](uint64_t programId, const std::string & name) {
                if (!m_session.IsRunning())
                {
                    m_nxdb.Uninstall(programId, name);
                }
            },
            [this](size_t index) { Post(static_cast<Action>(static_cast<int>(Action::AddOnFirst) + static_cast<int>(index))); },
            [this](size_t index, const std::string & name, const std::string & value) {
                m_pendingAddOnParams.push_back({index, name, value});
                Post(Action::SetAddOnParams);
            },
            [this] { m_nxdb.CheckNow(); },
        });
    m_generalDialog = std::make_unique<GeneralDialog>(m_window, m_session, m_settingsContext, m_assetDir, GeneralDialog::Host{[this] { UpdateStatusWidgets(); }, openPage});
    m_advancedDialog = std::make_unique<AdvancedDialog>(m_window, m_session, m_settingsContext, m_assetDir, openPage);
    m_controllerDialog = std::make_unique<ControllerDialog>(m_window, m_session, m_assetDir);
    m_controllerDialog->SetMappingChanged([this] { m_softwareKeyboard->MappingChanged(); });
    m_directoriesDialog = std::make_unique<DirectoriesDialog>(m_window, m_library, m_assetDir,
                                                        DirectoriesDialog::Host{
                                                            [this] { return !m_session.IsRunning() && m_pendingGame.empty(); },
                                                            [this] { RescanGames(); },
                                                            openPage,
                                                        });
    m_profilesDialog = std::make_unique<ProfilesDialog>(m_window, m_session, m_assetDir,
                                                        ProfilesDialog::Host{
                                                            [this] { return !m_session.IsRunning() && m_pendingGame.empty(); },
                                                            [this] { RefreshProfiles(); },
                                                            openPage,
                                                        });
    BindEvents();

    m_document->SetClass(m_window.DrawsWindowControls() ? "window-controls" : "system-controls", true);
    if (m_window.SystemTitleBarHeight() > 0)
    {
        if (Rml::Element * titleBar = m_document->GetElementById("title-bar"))
        {
            titleBar->SetProperty(Rml::PropertyId::Height, Rml::Property(static_cast<float>(m_window.SystemTitleBarHeight() + 6), Rml::Unit::DP));
        }
    }
    SetTitle({});
    ShowPanel(Panel::RomBrowser);
    UpdateStatusText();
    m_iconSize = GameIconSize();
    RefreshFirmwareVersion();
    RefreshProfiles();
    SettingsStore::GetInstance().RegisterCallback(NXUISetting::EnableDiscordPresence, DiscordSettingChanged, this);
    UpdateDiscord();
    ApplyLibraryOptions();
    ApplyIconSize();
    m_library.StartScan(m_session.Modules());
    WatchGameDirectories();
    RenderGames();
    m_document->Show(Rml::ModalFlag::None, Rml::FocusFlag::Document);
    return true;
}

void MainWindow::OpenGame(const std::string & path, int32_t programIndex)
{
    if(m_shaderProfileDialog && m_shaderProfileDialog->Busy())return;
    if (m_shaderImportDialog && m_shaderImportDialog->Busy())
    {
        return;
    }
    m_pendingGame = path;
    m_pendingProgramIndex = programIndex;
    m_launchReady = false;
    m_menuDirty = true;
}

void MainWindow::RequestQuit()
{
    m_firmwareDialog->CancelInstall();
    if(m_shaderProfileDialog)m_shaderProfileDialog->Cancel();
    if (!m_session.IsRunning() || m_session.IsLaunching() || m_session.ImportingShaders() || ConfirmStop(Tr("NXEmu - Exit")))
    {
        m_quit = true;
    }
}

void MainWindow::HandleEvent(const SDL_Event & event)
{
    if (!m_launchOptions.gpuCapture.empty() && event.type == SDL_EVENT_KEY_DOWN &&
        event.key.key == SDLK_G && (event.key.mod & SDL_KMOD_CTRL) && (event.key.mod & SDL_KMOD_SHIFT) &&
        !DialogOpen() && m_session.IsRunning() && GameArea())
    {
        if (!event.key.repeat) TriggerGpuCapture();
        return;
    }
    const Hotkeys::GamepadShortcut chord = Hotkeys::TrackGamepad(event);
    if (m_advancedDialog->HandleGamepad(event, chord))
    {
        return;
    }
    if (event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN && chord.buttons != 0 && !DialogOpen() && m_session.IsRunning() &&
        (SDL_GetWindowFlags(m_window.Handle()) & SDL_WINDOW_INPUT_FOCUS) != 0)
    {
        for (const HotkeyAction & hotkey : kHotkeyActions)
        {
            if (Hotkeys::GetGamepad(hotkey.id) == chord && (hotkey.action != Action::ExitFullscreen || m_window.IsFullscreen()))
            {
                Post(hotkey.action);
                return;
            }
        }
    }
    if (event.type == SDL_EVENT_MOUSE_MOTION || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_WHEEL)
    {
        m_mouseMovedAt = SDL_GetTicks();
        UpdateMouseCursor();
    }
    if (event.type == SDL_EVENT_DROP_FILE)
    {
        if (event.drop.data != nullptr)
        {
            if (!m_firmwareDialog->OfferSource(event.drop.data) && !DialogOpen())
            {
                OpenGame(event.drop.data);
            }
        }
        return;
    }
    if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP)
    {
        m_controllerDialog->HandleKey(event.key);
        if (m_advancedDialog->HandleKey(event.key))
        {
            return;
        }
    }
    // While an applet is shown it takes the keys; the keyboard passes them on to the emulated controller itself.
    if (!DialogOpen() && (m_softwareKeyboard->HandleEvent(event, m_session.IsValid() && m_session.IsRunning() ? &m_session.Modules() : nullptr) ||
                          m_miiEditor->HandleEvent(event) || m_appletMessage->HandleEvent(event)))
    {
        return;
    }
    if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE &&
        (m_menuBar->IsOpen() || m_gameMenu->IsOpen()))
    {
        m_menuBar->Close();
        m_gameMenu->Close();
        m_pendingGameMenu = nullptr;
        m_pendingSelectMenu = nullptr;
        return;
    }
    if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) && !DialogOpen())
    {
        for (const HotkeyAction & hotkey : kHotkeyActions)
        {
            if (!Hotkeys::Get(hotkey.id).Matches(event.key))
            {
                continue;
            }
            if (hotkey.action == Action::ExitFullscreen && !m_window.IsFullscreen())
            {
                continue;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
            {
                Post(hotkey.action);
            }
            return;
        }
        // Ctrl+F (Cmd+F on macOS) goes to the library search, unless a hotkey took it.
        if (Shortcut{SDLK_F, true}.Matches(event.key) && !m_session.IsRunning() && !m_session.IsLaunching())
        {
            if (event.type == SDL_EVENT_KEY_DOWN)
            {
                if (Rml::Element * search = m_document->GetElementById("games-search"))
                {
                    search->Focus();
                }
            }
            return;
        }
        m_session.HandleKey(event.key);
    }
    if (event.type == SDL_EVENT_WINDOW_HIT_TEST)
    {
        m_menuBar->Close();
        m_gameMenu->Close();
    }
    if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
    {
        m_gameMenu->Close();
    }
    m_window.HandleEvent(event);
}

void MainWindow::CaptureNotice(const std::string & text, uint64_t duration)
{
    if (Rml::Element* notice = m_document->GetElementById("gpu-capture"))
    {
        notice->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
        notice->SetClass("shown", !text.empty());
    }
    m_captureNoticeUntil = duration ? SDL_GetTicks() + duration : 0;
}

void MainWindow::TriggerGpuCapture()
{
    if (m_captureState == CaptureState::Recording) return;
    if (m_captureState == CaptureState::Finished)
    {
        CaptureNotice(Tr("GPU · Restart NXEmu for a new capture"), 5000);
        return;
    }
    if (m_session.IsPaused() || m_session.IsLaunching() || !m_session.IsValid())
    {
        CaptureNotice(Tr("GPU · Resume the game before capturing"), 4000);
        return;
    }
    const std::filesystem::path& path = m_launchOptions.gpuCapture;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
    {
        CaptureNotice(Tr("GPU · Capture unavailable"), 6000);
        return;
    }
    // Keep the last guest picture before the hot-start flush changes GPU timing.
    // This is the applet layer, without the desktop overlay or post-processing.
    uint32_t width{}, height{};
    std::vector<uint8_t> pixels = ReadGamePicture(m_session.Modules().Video(), width, height);
    std::filesystem::path trigger = path;
    trigger += ".start";
    if (!std::ofstream(trigger).is_open())
    {
        CaptureNotice(Tr("GPU · Cannot start capture"), 6000);
        return;
    }
    m_captureState = CaptureState::Recording;
    CaptureNotice(Tr("GPU · Recording… Keep playing"));
    if (!pixels.empty())
    {
        for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
        std::ofstream png(path.parent_path() / "preview.png", std::ios::binary);
        const auto write = [](void * ctx, void * data, int bytes) {
            static_cast<std::ofstream *>(ctx)->write(static_cast<const char *>(data), bytes);
        };
        if (!stbi_write_png_to_func(write, &png, width, height, 4, pixels.data(), width * 4) || !png.flush())
            LOG_WARNING(Frontend, "GPU capture: failed to save preview");
    }
}

void MainWindow::UpdateGpuCapture()
{
    const uint64_t now = SDL_GetTicks();
    if (m_captureNoticeUntil && now >= m_captureNoticeUntil) CaptureNotice({});
    if (m_captureState == CaptureState::Idle && m_gameShown && m_session.IsRunning())
    {
        m_captureState = CaptureState::Ready;
        CaptureNotice(Tr("Ctrl + Shift + G · GPU capture"), 8000);
    }
    if (m_captureState != CaptureState::Recording || now < m_capturePollAt) return;
    m_capturePollAt = now + 200;
    std::filesystem::path done = m_launchOptions.gpuCapture;
    std::filesystem::path failed = done;
    done += ".done";
    failed += ".error";
    std::error_code ec;
    uint64_t frames{};
    if (std::ifstream(done) >> frames && frames > 0)
    {
        m_captureState = CaptureState::Finished;
        CaptureNotice(Tr("GPU · Saved frames in NxEmu Captures GPU (%1)", {std::to_string(frames)}), 9000);
    }
    else if (std::filesystem::exists(failed, ec))
    {
        m_captureState = CaptureState::Finished;
        CaptureNotice(Tr("GPU · Capture interrupted, check the log"), 9000);
    }
    else if (!m_session.IsRunning() && !m_session.ReleasePending())
    {
        // The recorder writes the frames it has when a stopped game releases its modules.
        // It had none, and is ready for the next game.
        m_captureState = CaptureState::Idle;
        CaptureNotice({});
    }
}

void MainWindow::Update()
{
    m_shaderProfileDialog->Update();
    if(!m_shaderProfileDialog->Busy())RunPendingWork();
    m_session.Update(!m_firmwareDialog->Installing() && !m_shaderProfileDialog->Busy());
    if (!m_launchOptions.gpuCapture.empty()) UpdateGpuCapture();
    if (!m_session.IsValid() && !m_session.IsLaunching())
    {
        m_quit = true;
        return;
    }
    if (m_detailsReload && !m_session.IsRunning() && !m_session.ReleasePending())
    {
        m_detailsReload = false;
        RequestSelectedDetails();
    }
    {
        ISystemModules * modules = m_session.IsValid() && m_session.IsRunning() ? &m_session.Modules() : nullptr;
        m_softwareKeyboard->Update(modules);
        m_miiEditor->Update(modules);
        m_appletMessage->Update(modules);
    }
    m_aboutDialog->Update();
    m_firmwareDialog->Update();
    m_shaderImportDialog->Update();
    m_controllerDialog->Update();
    m_generalDialog->Update();
    m_advancedDialog->Update();
    if (m_settingsContext.IsGame() && !m_generalDialog->IsVisible() && !m_advancedDialog->IsVisible())
    {
        m_settingsContext.Global();
    }
    m_directoriesDialog->Update();
    m_profilesDialog->Update();
    m_modsDialog->Update();
    m_detailsPanel->Update();
    SyncInterfaceLanguage();
    // Once the worker reports completion all results are ready, even if the
    // entire scan happened between two UI updates.
    const bool scanning = m_library.Scanning();
    std::vector<FoundGame> found;
    if (m_library.TakeFound(found))
    {
        AddGames(std::move(found));
    }
    if (!scanning && m_rescanning)
    {
        FinishRescan();
    }
    if (scanning != m_gamesScanning)
    {
        m_gamesScanning = scanning;
        m_gamesDirty = true;
        if (!m_gamesScanning)
        {
            // NXDB downloads the shader pack of each installed game version
            std::vector<std::pair<uint64_t, std::string>> library;
            for (const GameEntry & game : m_games)
            {
                if (game.programId != 0)
                {
                    library.emplace_back(game.programId, game.version);
                }
            }
            m_nxdb.SetLibrary(std::move(library));
        }
    }
    if (m_nxdb.TakeChanged())
    {
        m_detailsDirty = true;
        m_modsDialog->Refresh();
    }
    if (const uint64_t installed = m_nxdb.TakeInstalledTitle(); installed != 0)
    {
        m_modsDialog->Refresh();
        if (installed == m_details.programId)
        {
            // The new or removed mod updates the add-ons list
            m_details.path.clear();
            m_detailsReload = true;
        }
    }
    UpdateScanIndicator();
    if (m_gamesDirty)
    {
        RenderGames();
    }
    GameDetails details;
    if (m_library.TakeDetails(details))
    {
        // An update switched on or off changes the version the list shows: read it again.
        if (m_addOnsChanged)
        {
            m_addOnsChanged = false;
            m_rescanGames = true;
        }
        if (details.path == m_selectedPath)
        {
            m_details = std::move(details);
            m_detailsDirty = true;
        }
    }
    if (m_detailsDirty)
    {
        RenderDetails();
        m_modsDialog->Refresh();
    }
    if (m_panel == Panel::RomBrowser && !uiSettings.gameListView && uiSettings.fitCardsToWidth)
    {
        const Rml::Vector2i viewport = m_window.Context()->GetDimensions();
        if (viewport != m_fitGridViewport)
        {
            // Measure the new width before sizing the cards to avoid a frame with fewer columns.
            m_document->UpdateDocument();
            m_fitGridViewport = viewport;
        }
    }
    // The cards in place are resized; the rows in sight are worked out again below, without rebuilding them
    // all (a rebuild at each step of a window resize made the covers blink)
    if (!uiSettings.gameListView && EffectiveIconSize() != m_appliedIconSize)
    {
        ApplyIconSize();
    }
    RenderVisibleGames();
    LoadPendingIcons();
    LayoutList();
    if (m_fitWindow)
    {
        m_fitWindow = false;
        FitWindowToCards();
    }
    if (m_pendingIconSize != 0 && m_pendingIconSize != m_iconSize)
    {
        m_iconSize = m_pendingIconSize;
        m_iconSizeChanged = SDL_GetTicks();
        ApplyIconSize();
    }
    m_pendingIconSize = 0;
    if (m_iconSizeChanged != 0 && SDL_GetTicks() - m_iconSizeChanged >= kIconSizeSaveDelayMs)
    {
        SaveIconSize();
    }
    SyncPhase();
    m_playTime.SetPlaying(m_phase == EmulatorSession::Phase::Running ? m_playingProgram : 0);
    UpdateShaderProgress();
    // Games copied into or removed from the game directories show up without a click; nothing
    // is looked at while a game plays.
    const bool canScan = m_phase == EmulatorSession::Phase::Idle && !m_session.ReleasePending() &&
                         m_pendingGame.empty() && !m_firmwareDialog->Installing();
    m_watcher.SetPaused(!canScan || m_library.Scanning());
    if (canScan && !m_library.Scanning() && m_watcher.TakeChange())
    {
        m_rescanGames = true;
    }
    if (m_rescanGames && canScan && !m_library.Scanning())
    {
        m_rescanGames = false;
        RescanGames();
    }
    SyncWindowState();
    UpdateMouseCursor();
    if (const uint64_t now = SDL_GetTicks(); now - m_lastMeasure >= (m_performance->Shown() ? m_performance->Interval() : kStatusIntervalMs))
    {
        m_lastMeasure = now;
        MeasureGame();
    }
    if (const uint64_t now = SDL_GetTicks(); now - m_lastStatusUpdate >= kStatusIntervalMs)
    {
        m_lastStatusUpdate = now;
        UpdateStatusWidgets();
    }
    if (m_hotkeyRevision != Hotkeys::Revision())
    {
        m_hotkeyRevision = Hotkeys::Revision();
        m_menuDirty = true;
    }
    if (m_menuDirty && !m_menuBar->IsOpen())
    {
        m_menuDirty = false;
        RebuildMenu();
    }
    const Rml::Context * context = m_document->GetContext();
    const float width = static_cast<float>(context->GetDimensions().x) / context->GetDensityIndependentPixelRatio();
    m_document->SetClass("narrow", width < kNarrowWidth);
    m_document->SetClass("compact", width < kCompactWidth);
    const float density = context->GetDensityIndependentPixelRatio();
    const float menuWidth = m_document->GetElementById("menu-bar")->GetOffsetWidth() / density;
    const float windowSpace = m_window.DrawsWindowControls() ? 150.0f : 82.0f;
    const float titleSpace = width - menuWidth - windowSpace;
    const bool showsSecondary = titleSpace >= 400.0f;
    const bool showsEmulationControls = m_document->IsClassSet("game-controls-visible") && showsSecondary;
    // Remembered while hidden, so the frame it reappears in already makes room for it.
    if (const float cpuBackendWidth = m_document->GetElementById("title-cpu-backend")->GetOffsetWidth() / density; cpuBackendWidth > 0.0f)
    {
        m_cpuBackendWidth = cpuBackendWidth;
    }
    const bool showsCpuBackend = m_document->IsClassSet("show-cpu-backend") && showsSecondary;
    const float buttonsSpace = 230.0f + (showsEmulationControls ? 150.0f : 0.0f) + (showsCpuBackend ? m_cpuBackendWidth + 12.0f : 0.0f);
    m_document->SetClass("title-hide-settings", titleSpace < buttonsSpace);
    // The game name shrinks into what the buttons leave, then goes once too little of it would show.
    m_document->SetClass("title-hide-text", titleSpace < buttonsSpace + 140.0f);
    m_document->SetClass("title-hide-secondary", !showsSecondary);
    m_document->SetClass("title-minimal", titleSpace < 260.0f);
    m_tooltip->Update(m_menuBar->IsOpen() || (m_gameMenu->IsOpen() && !m_gameMenu->Hovered()));
    m_window.Context()->Update();
    if (UiDialogWindow * dialogWindow = m_window.DialogWindow())
    {
        if (m_dialogTooltip == nullptr && dialogWindow->Context() != nullptr)
        {
            m_dialogTooltip = std::make_unique<Tooltip>(dialogWindow->Context(), m_assetDir);
        }
        if (m_dialogTooltip != nullptr)
        {
            m_dialogTooltip->Update(!dialogWindow->IsShown());
        }
        dialogWindow->Update();
    }
    LayoutGameArea();
}

bool MainWindow::Still() const
{
    return !m_shaderProfileDialog->Busy() && !m_shaderImportDialog->Busy() && m_phase != EmulatorSession::Phase::Loading && m_pendingGame.empty() && !m_firmwareDialog->Installing() && !m_controllerDialog->Listening() && !m_profilesDialog->Busy() &&
           m_window.Context()->GetNextUpdateDelay() > 0 && (m_window.DialogWindow() == nullptr || m_window.DialogWindow()->Still());
}

bool MainWindow::DialogOpen() const
{
    return m_shaderProfileDialog->IsVisible() || m_shaderImportDialog->IsVisible() || m_aboutDialog->IsVisible() || m_firmwareDialog->IsVisible() || m_controllerDialog->IsVisible() || m_generalDialog->IsVisible() || m_advancedDialog->IsVisible() || m_directoriesDialog->IsVisible() ||
           m_profilesDialog->IsVisible() || m_modsDialog->IsVisible();
}

void MainWindow::OnModulesReleasing()
{
    if(m_shaderProfileDialog)m_shaderProfileDialog->CancelAndWait();
    if (m_library.Scanning())
    {
        m_library.StopScan();
        m_rescanGames = true;
    }
    m_library.StopDetails();
    m_details = {};
    m_detailsDirty = true;
    m_detailsReload = true;
    m_controllerDialog->Abandon();
    m_profilesDialog->Abandon();
    m_softwareKeyboard->Abandon();
    m_miiEditor->Abandon();
    m_appletMessage->Abandon();
    m_window.DetachVideo();
}

void MainWindow::OnModulesReady(bool gameStarting)
{
    // A launch-time default; the A/B menu can still switch it during the session.
    const char * legacy = std::getenv("NXEMU_FSR_LEGACY");
    if (legacy != nullptr && (legacy[0] == '0' || legacy[0] == '1') && legacy[1] == '\0')
        SettingsStore::GetInstance().SetBool(NXVideoSetting::FsrLegacyBenchmark, legacy[0] == '1');

    m_firmwareDialog->SetLoader(m_session.Modules().Systemloader());
    if (gameStarting)
    {
        AttachVideo();
    }
}

void MainWindow::OnGameStarted(const std::string & path)
{
    // An import session never plays the game, and the window does not show it.
    if (m_session.ImportingShaders())
    {
        return;
    }
    const GameEntry * game = FindLibraryGame(m_games, path);
    const bool hasIcon = game != nullptr && !game->icon.empty();
    m_document->SetClass("has-game-icon", hasIcon);
    if (Rml::Element * icon = m_document->GetElementById("title-game-icon"))
    {
        if (hasIcon)
        {
            icon->SetAttribute("src", game->icon);
        }
        else
        {
            icon->RemoveAttribute("src");
        }
    }
    SetTitle(game != nullptr ? game->title : SettingsStore::GetInstance().GetString(NXCoreSetting::GameName));
    m_menuDirty = true;
    m_library.AddRecentFile(path);
    m_gamesDirty = true;
    m_applyStartOptions = true;
}

void MainWindow::OnSessionError(const std::string & message)
{
    if (m_launchOptions.exitOnError)
    {
        std::cerr << "NXEmu: " << message << '\n';
        m_hadSessionError = true;
        m_quit = true;
        return;
    }
    g_notify->DisplayError(message.c_str(), "NXEmu");
}

void MainWindow::OnShaderImportFinished(const std::string & error)
{
    m_menuDirty = true;
    m_shaderImportDialog->Finished(error);
}

void MainWindow::Post(Action action)
{
    m_pendingActions.push_back(action);
}

void MainWindow::RunPendingWork()
{
    std::vector<Action> actions;
    actions.swap(m_pendingActions);
    for (const Action action : actions)
    {
        Run(action);
    }
    if (!actions.empty() && m_gameMenu->IsOpen() && m_gameMenu->Origin() != nullptr && m_pendingSelectMenu == nullptr &&
        m_gameMenu->Origin()->IsClassSet("select"))
    {
        m_pendingSelectMenu = m_gameMenu->Origin();
    }
    if (m_pendingGameMenu != nullptr)
    {
        Rml::Element * origin = m_pendingGameMenu;
        m_pendingGameMenu = nullptr;
        ShowGameMenu(origin);
    }
    if (m_pendingSelectMenu != nullptr)
    {
        Rml::Element * origin = m_pendingSelectMenu;
        m_pendingSelectMenu = nullptr;
        ShowSelectMenu(origin);
    }
    if (!m_pendingGame.empty() && !m_firmwareDialog->IsVisible())
    {
        if (!m_launchReady)
        {
            m_launchReady = true;
            AnnounceGame(m_pendingGame);
            // Render the library artwork before opening the game card to check its firmware.
            if (!m_session.IsRunning())
            {
                return;
            }
        }
        if (!m_launchOptions.headless && !m_launchOptions.exitOnError && m_firmwareOfferedFor != m_pendingGame && !m_session.IsRunning())
        {
            m_firmwareOfferedFor = m_pendingGame;
            char version[64]{};
            if (m_session.Modules().Systemloader().GetGameCardFirmwareUpdate(m_pendingGame.c_str(), version, sizeof(version)) != 0)
            {
                m_firmwareDialog->OfferFromGame(m_pendingGame, version);
                return;
            }
        }
        if (WaitForShaderPack())
        {
            return;
        }
        m_launchReady = false;
        std::string path;
        path.swap(m_pendingGame);
        const int32_t programIndex = m_pendingProgramIndex;
        m_pendingProgramIndex = 0;
        m_firmwareOfferedFor.clear();
        m_session.LoadGame(path, programIndex);
    }
}

const MainWindow::SpeedSetting MainWindow::kSpeedSettings[2] = {
    {Action::ToggleBackgroundReadbacks, NXVideoSetting::SystemBackgroundGpuReadbacks, NXVideoSetting::GameBackgroundGpuReadbacks,
     TrMark("Readbacks in the background"), TrMark("Can gain FPS, but can cause halos or corruption in some games.")},
    {Action::ToggleSkipReadbackWait, NXVideoSetting::SystemSkipReadbackWait, NXVideoSetting::GameSkipReadbackWait,
     TrMark("Skip pending readback waits"), TrMark("Can gain FPS when games read GPU buffers every frame, but may read 1-frame-old data.")},
};
// The game's NXDB shader pack is fetched before it starts when the background download has not got to it yet. The
// loading screen waits for it, for at most kShaderPackWait: a slow or offline download never holds the game back.
bool MainWindow::WaitForShaderPack()
{
    constexpr auto kShaderPackWait = std::chrono::seconds(20);
    if (!m_shaderWaitFor.empty() && m_shaderWaitFor != m_pendingGame)
    {
        m_shaderWaitFor.clear();
    }
    if (m_shaderWaitFor.empty())
    {
        const auto game = std::find_if(m_games.begin(), m_games.end(), [this](const GameEntry & entry) { return entry.path == m_pendingGame; });
        if (game == m_games.end() || game->programId == 0 || !m_nxdb.FetchShaderPackNow(game->programId, game->version))
        {
            return false;
        }
        m_shaderWaitFor = m_pendingGame;
        m_shaderWaitEnd = std::chrono::steady_clock::now() + kShaderPackWait;
        m_loadingScreen->SetNote(Tr("Downloading the shader pack from NXDB..."));
        m_loadingScreen->Update(); // the session has not started: nothing else refreshes the loading screen yet
        return true;
    }
    if (m_nxdb.FetchingShaderPack() && std::chrono::steady_clock::now() < m_shaderWaitEnd)
    {
        m_loadingScreen->Update();
        return true;
    }
    m_shaderWaitFor.clear();
    m_loadingScreen->SetNote({});
    return false;
}

const MainWindow::AccuracyChoice MainWindow::kAccuracyChoices[] = {
    {Action::SpeedAccuracyUseSystem, UseSystemSetting, TrMark("Use system setting"), TrMark("Follows the accuracy chosen in the settings.")},
    {Action::SpeedAccuracyAutomatic, static_cast<int32_t>(GpuAccuracy::Automatic), TrMark("Automatic"), TrMark("Use the recommended settings for this game.")},
    {Action::SpeedAccuracyNormal, static_cast<int32_t>(GpuAccuracy::Normal), TrMark("Normal"), TrMark("Faster. Some effects can be missing or flicker.")},
    {Action::SpeedAccuracyHigh, static_cast<int32_t>(GpuAccuracy::High), TrMark("High"), TrMark("Closer to the console, slower in some games.")},
    {Action::SpeedAccuracyExtreme, static_cast<int32_t>(GpuAccuracy::Extreme), TrMark("Extreme"), TrMark("Use stricter synchronization for troubleshooting.")},
    {Action::SpeedAccuracyCustom, static_cast<int32_t>(GpuAccuracy::Custom), TrMark("Custom"), TrMark("The behaviors chosen in the debug settings.")},
};

static bool TesterSettingsShown()
{
    return SettingsStore::GetInstance().DebugSettingsEnabled();
}

static bool AccuracyChoiceOffered(int32_t value)
{
    return value != UseSystemSetting || SettingsStore::GetInstance().GetBool(NXCoreSetting::EmulationRunning);
}

void MainWindow::Run(Action action)
{
    if (action >= Action::CheatFirst)
    {
        if (m_session.IsValid() && m_session.IsRunning())
        {
            // The menu may be older than the cheat state: switch what the cheat is now
            std::pair<uint32_t, std::optional<bool>> search{static_cast<uint32_t>(static_cast<int>(action) - static_cast<int>(Action::CheatFirst)), std::nullopt};
            m_session.Modules().OperatingSystem().VisitCheats(
                [](uint32_t id, const char *, const char *, bool enabled, void * context) {
                    std::pair<uint32_t, std::optional<bool>> & search = *static_cast<std::pair<uint32_t, std::optional<bool>> *>(context);
                    if (id == search.first)
                    {
                        search.second = enabled;
                    }
                }, &search);
            if (search.second)
            {
                m_session.Modules().Systemloader().SetCheatEnabled(search.first, !*search.second);
            }
        }
        m_menuDirty = true;
        return;
    }
    RunningGameSettings settings;
    for (const auto & choice : kAccuracyChoices)
    {
        if (choice.action == action)
        {
            settings.SetInt(NXCoreSetting::GameGpuAccuracy, choice.value);
            m_session.FlushSettings();
            UpdateStatusWidgets();
            return;
        }
    }
    switch (action)
    {
    case Action::SelectCustomPresentation:
        ActivateCustomPresentation(settings);
        m_session.FlushSettings();
        UpdateStatusWidgets();
        break;
    case Action::ToggleBackgroundReadbacks: ToggleSpeedSetting(NXVideoSetting::GameBackgroundGpuReadbacks); break;
    case Action::ToggleSkipReadbackWait: ToggleSpeedSetting(NXVideoSetting::GameSkipReadbackWait); break;
    case Action::DownscaleBilinear:
    case Action::DownscaleArea:
        ActivateCustomPresentation(settings);
        settings.SetInt(NXVideoSetting::DownscalingFilter, action == Action::DownscaleArea ? 1 : 0);
        m_session.FlushSettings();
        UpdateStatusWidgets();
        break;
    case Action::FsrBenchmarkLegacy:
    case Action::FsrBenchmarkOptimized:
        if (settings.GetInt(NXVideoSetting::GameScalingFilter) != static_cast<int>(ScalingFilter::Fsr) &&
            settings.GetInt(NXVideoSetting::GameScalingFilter) != static_cast<int>(ScalingFilter::FsrEasu))
            settings.SetInt(NXVideoSetting::GameScalingFilter, static_cast<int>(ScalingFilter::Fsr));
        settings.SetBool(NXVideoSetting::FsrLegacyBenchmark, action == Action::FsrBenchmarkLegacy);
        m_session.FlushSettings();
        UpdateStatusWidgets();
        break;

    case Action::LoadFile: LoadFile(); break;
    case Action::OpenAbout: m_aboutDialog->Show(); break;
    case Action::InstallFirmware:
        if (!m_session.IsRunning() && m_pendingGame.empty())
        {
            m_firmwareDialog->Show();
        }
        break;
    case Action::Exit: RequestQuit(); break;
    case Action::PauseOrContinue: m_session.TogglePause(); break;
    case Action::Stop: StopGame(); break;
    case Action::Restart:
        if (m_session.IsValid() && m_session.IsRunning())
        {
            const std::string path = SettingsStore::GetInstance().GetString(NXCoreSetting::GameFile);
            if (!path.empty() && ConfirmStop(Tr("Restart")))
            {
                m_session.Stop();
                OpenGame(path);
            }
        }
        break;
    case Action::ToggleCheatsButton:
        uiSettings.showCheatsButton = !uiSettings.showCheatsButton;
        SaveUISetting();
        SyncPhase();
        m_menuDirty = true;
        break;
    case Action::ToggleAllCheats:
        if (m_session.IsValid() && m_session.IsRunning())
        {
            // On unless every cheat already is, decided from the state now and not from the menu
            std::vector<std::pair<uint32_t, bool>> states;
            m_session.Modules().OperatingSystem().VisitCheats(
                [](uint32_t id, const char *, const char *, bool enabled, void * context) {
                    static_cast<std::vector<std::pair<uint32_t, bool>> *>(context)->emplace_back(id, enabled);
                }, &states);
            const bool enable = !std::all_of(states.begin(), states.end(), [](const std::pair<uint32_t, bool> & state) { return state.second; });
            for (const std::pair<uint32_t, bool> & state : states)
            {
                if (state.second != enable)
                {
                    m_session.Modules().Systemloader().SetCheatEnabled(state.first, enable);
                }
            }
        }
        m_menuDirty = true;
        break;
    case Action::ReloadCheats:
        if (m_session.IsValid() && m_session.IsRunning())
        {
            if (m_session.Modules().Systemloader().ReloadCheats())
            {
                LOG_INFO(Frontend, "Cheat reload queued");
                m_menuDirty = true;
            }
            else
            {
                g_notify->DisplayError(Tr("The cheat files could not be reloaded. Check the log for details.").c_str(),
                                       Tr("Reload cheats").c_str());
            }
        }
        break;
    case Action::ToggleEmulationControls:
        uiSettings.showEmulationControls = !uiSettings.showEmulationControls;
        SaveUISetting();
        m_menuDirty = true;
        SyncPhase();
        break;
    case Action::ToggleStartGamesInFullscreen:
        SettingsStore::GetInstance().SetBool(NXUISetting::StartGamesInFullscreen, !uiSettings.startGamesInFullscreen);
        SaveUISetting();
        m_menuDirty = true;
        break;
    case Action::ToggleStartGamesWithUiHidden:
        SettingsStore::GetInstance().SetBool(NXUISetting::StartGamesWithUiHidden, !uiSettings.startGamesWithUiHidden);
        SaveUISetting();
        m_menuDirty = true;
        break;
    case Action::ToggleAirplaneMode:
    {
        SettingsStore & settings = SettingsStore::GetInstance();
        settings.SetBool(NXOsSetting::AirplaneMode, !settings.GetBool(NXOsSetting::AirplaneMode));
        m_menuDirty = true;
        break;
    }
    case Action::TogglePerformance:
        uiSettings.showPerformance = !uiSettings.showPerformance;
        SaveUISetting();
        m_menuDirty = true;
        break;
    case Action::ToggleHideUi:
        if (m_session.IsRunning())
        {
            m_hideUi = !m_hideUi;
            m_menuDirty = true;
        }
        break;
    case Action::ExportMenuGameShaders:
    {
        if(m_session.IsRunning() || m_shaderProfileDialog->Busy())break;
        const auto game=std::find_if(m_games.begin(),m_games.end(),[&](const GameEntry& item){return item.path==m_menuGame;});
        if(game==m_games.end() || !game->programId)break;
        const auto cache=GameCache::Directory(Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir),game->programId);
        // NACP slot zero is American English. Use the game's own English
        // name for portable filenames, independent of the UI language.
        std::string profile_title=game->title;
        std::vector<uint8_t> control(0x4000);
        uint32_t actual{};
        if(m_session.Modules().Systemloader().GetPMControlData(game->programId,control.data(),
                static_cast<uint32_t>(control.size()),actual)==LoaderResultStatus::Success && actual>=0x200) {
            const auto end=std::find(control.begin(),control.begin()+0x200,uint8_t{});
            if(end!=control.begin())profile_title.assign(control.begin(),end);
        }
        m_shaderProfileDialog->Prepare(m_session.Modules().Video(),game->path,game->programId,cache,std::move(profile_title));
        break;
    }
    case Action::ImportMenuGameShaders:
    {
        if(m_session.IsRunning() || m_shaderProfileDialog->Busy() || m_shaderImportDialog->Busy() || !m_pendingGame.empty())break;
        const auto game=std::find_if(m_games.begin(),m_games.end(),[&](const GameEntry& item){return item.path==m_menuGame;});
        if(game==m_games.end() || !game->programId)break;
        const std::string root=Common::FS::PathToUTF8String(std::filesystem::path{Common::FS::ToU8String(game->path)}.parent_path());
        const std::string filter=FileFilter({{Tr("NXEmu shaders"),"*.nxshader"}});
        Path chosen;
        if(!FileSelect(m_window.NativeHandle(),root.c_str(),filter.c_str(),true,chosen))break;
        // The game loads in the background to read its shaders and stops before it runs; the dialog
        // shows the progress. The file is checked there, so a file for another game is refused after loading.
        m_shaderImportDialog->Start(game->path,game->title,static_cast<const char*>(chosen));
        break;
    }
    case Action::ExportMenuGameRecipes:
    case Action::ImportMenuGameRecipes:
    {
        // CPU code recipes: which game functions the AOT tier compiled, no code. A pack holds one game version.
        if(m_session.IsRunning())break;
        const std::vector<GameEntry>::const_iterator game=std::find_if(m_games.begin(),m_games.end(),[&](const GameEntry& item){return item.path==m_menuGame;});
        if(game==m_games.end() || !game->programId)break;
        const std::string root=Common::FS::PathToUTF8String(std::filesystem::path{Common::FS::ToU8String(game->path)}.parent_path());
        const std::string filter=FileFilter({{Tr("NXEmu CPU code"),"*.nxaotpack"}});
        const std::string title=Tr("CPU code");
        Path chosen;
        if(action==Action::ExportMenuGameRecipes)
        {
            std::string name=game->title;
            for(char & c : name)
            {
                if(std::strchr("<>:\"/\\|?*",c) || static_cast<unsigned char>(c)<0x20)c='_';
            }
            char id[24];
            std::snprintf(id,sizeof(id),"%016llX",static_cast<unsigned long long>(game->programId));
            name+=" ["+std::string(id)+"][v"+game->version+"].nxaotpack";
            if(!FileSave(m_window.NativeHandle(),root.c_str(),filter.c_str(),name.c_str(),chosen))break;
            const uint64_t functions=m_session.Modules().Cpu().ExportAotRecipes(game->programId,game->version.c_str(),static_cast<const char*>(chosen));
            const std::string message=functions!=0
                ? Tr("Exported %1 functions for version %2.",{std::to_string(functions),game->version})
                : Tr("No CPU code to export for version %1 yet. Play this version first with the AOT tier on.",{game->version});
            g_notify->DisplayError(message.c_str(),title.c_str());
        }
        else
        {
            if(!FileSelect(m_window.NativeHandle(),root.c_str(),filter.c_str(),true,chosen))break;
            const int64_t added=m_session.Modules().Cpu().ImportAotRecipes(static_cast<const char*>(chosen),game->programId);
            const std::string message=added>=0 ? Tr("Imported %1 new functions. They are compiled when the game starts.",{std::to_string(added)})
                : added==-2 ? Tr("This file is for another game.")
                : Tr("This file is not a valid NXEmu CPU code file.");
            g_notify->DisplayError(message.c_str(),title.c_str());
        }
        break;
    }
    case Action::StartMenuGame: OpenGame(m_menuGame); break;
    case Action::OpenMenuGameDirectory:
        OpenDirectory(Common::FS::PathToUTF8String(std::filesystem::path{Common::FS::ToU8String(m_menuGame)}.parent_path()));
        break;
    case Action::CopyMenuGamePath: SDL_SetClipboardText(m_menuGame.c_str()); break;
    case Action::ConfigureMenuGame:
    case Action::OpenMenuGameSaves:
    case Action::ClearMenuGameCache:
    {
        const auto game = std::find_if(m_games.begin(), m_games.end(), [this](const GameEntry & entry) { return entry.path == m_menuGame; });
        if (game == m_games.end() || game->programId == 0)
        {
            break;
        }
        const std::filesystem::path cacheRoot = Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir);
        if (action == Action::ConfigureMenuGame)
        {
            if (m_settingsContext.Game(game->programId, game->title))
            {
                ShowSettingsPage(SettingsPage::General);
            }
        }
        else if (action == Action::OpenMenuGameSaves)
        {
            OpenGameFolder(Action::OpenSelectedSaveDirectory, game->programId);
        }
        else if (!m_session.IsRunning())
        {
            const std::string message = Tr("Delete all shaders for %1, including the ones you recorded and imported?\n\nThe game will stutter while its shaders are built again. Export them first to keep them.", {game->title});
            const std::string title = Tr("Reset shaders");
            if (g_notify->Query(message.c_str(), title.c_str()) == NotificationResponse::Yes)
            {
                std::string error;
                if (!GameCache::Clear(cacheRoot, game->programId, error))
                {
                    const std::string failure = Tr("Could not delete the shaders: %1", {error});
                    g_notify->DisplayError(failure.c_str(), title.c_str());
                }
                m_details = {};
                RequestSelectedDetails();
            }
        }
        break;
    }
    case Action::ToggleDockedMode: SetDockedMode(!IsDocked()); break;
    case Action::SetDockedMode: SetDockedMode(true); break;
    case Action::SetHandheldMode: SetDockedMode(false); break;
    case Action::ToggleGameDetails:
        uiSettings.showGameDetails = !uiSettings.showGameDetails;
        SaveUISetting();
        ApplyLibraryOptions();
        RequestSelectedDetails();
        break;
    case Action::OpenSelectedSaveDirectory:
    case Action::OpenSelectedCacheDirectory:
    case Action::OpenShaderProfilesDirectory:
    case Action::OpenSelectedModDirectory:
        if (const GameEntry * game = SelectedGame())
        {
            OpenGameFolder(action, game->programId);
        }
        break;
    case Action::PlaySelectedGame:
        if (!m_selectedPath.empty())
        {
            OpenGame(m_selectedPath);
        }
        break;
    case Action::ToggleCardInformation:
        uiSettings.showCardInformation = !uiSettings.showCardInformation;
        SaveUISetting();
        ApplyLibraryOptions();
        break;
    case Action::ShowGridView:
    case Action::ShowListView:
        if (uiSettings.gameListView != (action == Action::ShowListView))
        {
            uiSettings.gameListView = action == Action::ShowListView;
            SaveUISetting();
            ApplyLibraryOptions();
            m_gamesDirty = true;
        }
        break;
    case Action::TogglePlayTime:
        uiSettings.showPlayTime = !uiSettings.showPlayTime;
        SaveUISetting();
        ApplyLibraryOptions();
        break;
    case Action::ToggleCardTitle:
        uiSettings.showCardTitle = !uiSettings.showCardTitle;
        SaveUISetting();
        ApplyLibraryOptions();
        break;
    case Action::ToggleFitToWidth:
        uiSettings.fitCardsToWidth = !uiSettings.fitCardsToWidth;
        SaveUISetting();
        ApplyLibraryOptions();
        ApplyIconSize();
        m_shownDirty = true;
        break;
    case Action::ToggleSpeedLimit:
    case Action::SpeedLimited:
    case Action::SpeedUnlocked:
    case Action::SpeedUncapped:
    {
        // The shortcut steps through the modes in turn; the menu picks one.
        static constexpr SpeedMode kNext[] = {SpeedMode::Unlocked, SpeedMode::Uncapped, SpeedMode::Limited};
        SpeedMode mode = kNext[static_cast<int>(CurrentSpeedMode())];
        if (action == Action::SpeedLimited) mode = SpeedMode::Limited;
        if (action == Action::SpeedUnlocked) mode = SpeedMode::Unlocked;
        if (action == Action::SpeedUncapped) mode = SpeedMode::Uncapped;
        SetSpeedMode(mode);
        m_session.FlushSettings();
        m_menuDirty = true;
        UpdateStatusText();
        break;
    }
    case Action::OpenAppDirectory: OpenDirectory(Common::FS::GetYuzuPathString(Common::FS::YuzuPath::YuzuDir)); break;
    case Action::OpenLogDirectory: OpenDirectory(Common::FS::GetYuzuPathString(Common::FS::YuzuPath::LogDir)); break;
    case Action::OpenCrashDirectory: OpenDirectory(Common::FS::GetYuzuPathString(Common::FS::YuzuPath::CrashDumpsDir)); break;
    case Action::ToggleFullscreen:
        if (m_session.IsRunning() || m_window.IsFullscreen())
        {
            m_window.SetFullscreen(!m_window.IsFullscreen());
        }
        break;
    case Action::ExitFullscreen: m_window.SetFullscreen(false); break;
    case Action::ResetWindowSize720p: ResetWindowSize(1280, 720); break;
    case Action::ResetWindowSize900p: ResetWindowSize(1600, 900); break;
    case Action::ResetWindowSize1080p: ResetWindowSize(1920, 1080); break;
    case Action::OpenDiscord: OpenUrl(kDiscordUrl); break;
    case Action::OpenReportIssues: OpenUrl(kReportUrl); break;
    case Action::OpenSettings:
        m_settingsContext.Global();
        ShowSettingsPage(SettingsPage::General);
        break;
    case Action::ConfigureSelectedGame:
        if (const GameEntry * game = SelectedGame(); game != nullptr && m_settingsContext.Game(game->programId, game->title))
        {
            ShowSettingsPage(SettingsPage::General);
        }
        break;
    case Action::OpenProfiles: m_settingsContext.Global(); ShowSettingsPage(SettingsPage::Profiles); break;
    case Action::OpenGameDirectories: m_settingsContext.Global(); ShowSettingsPage(SettingsPage::Directories); break;
    case Action::ConfigureControllers:
        if (m_session.IsValid())
        {
            m_controllerDialog->Show();
        }
        break;
    case Action::CopyVersion:
        SDL_SetClipboardText(VER_FILE_VERSION_STR);
        m_versionCopiedUntil = SDL_GetTicks() + kVersionCopiedMs;
        ShowVersion();
        break;
    default:
    {
        const int scale = static_cast<int>(action) - static_cast<int>(Action::ResolutionScaleFirst);
        if (scale >= 0 && scale < kResolutionScaleCount)
        {
            if (!m_session.IsRunning())
            {
                settings.SetInt(NXVideoSetting::GameResolutionSetup, scale);
                m_session.FlushSettings();
                UpdateStatusWidgets();
            }
            break;
        }
        const int profile = static_cast<int>(action) - static_cast<int>(Action::ProfileFirst);
        if (profile >= 0 && static_cast<int>(action) < static_cast<int>(Action::ResolutionScaleFirst))
        {
            if (!m_session.IsRunning() && profile < static_cast<int>(m_profiles.size()))
            {
                UserProfiles::SetActive(profile);
                m_session.FlushSettings();
                UpdateStatusWidgets();
            }
            break;
        }
        const int aa = static_cast<int>(action) - static_cast<int>(Action::AntiAliasingFirst);
        if (aa >= 0 && aa < static_cast<int>(AntiAliasing::MaxEnum))
        {
            ActivateCustomPresentation(settings);
            settings.SetInt(NXVideoSetting::GameAntiAliasing, aa);
            m_session.FlushSettings();
            UpdateStatusWidgets();
            break;
        }
        const int filter = static_cast<int>(action) - static_cast<int>(Action::ScalingFilterFirst);
        if (filter >= 0 && static_cast<int>(action) < static_cast<int>(Action::AddOnFirst) && (IsManualScalingFilter(static_cast<ScalingFilter>(filter)) || IsAutomaticScalingFilter(static_cast<ScalingFilter>(filter))))
        {
            const bool migrate_easu = filter == static_cast<int>(ScalingFilter::Fsr) &&
                settings.GetInt(NXVideoSetting::GameScalingFilter) == static_cast<int>(ScalingFilter::FsrEasu);
            SelectPresentationFilter(settings, static_cast<ScalingFilter>(filter));
            if (migrate_easu) settings.SetInt(NXVideoSetting::GameFSPSharpness, FsrSharpness::StoredMaximum);
            m_session.FlushSettings();
            UpdateStatusWidgets();
            break;
        }
        const int sort = static_cast<int>(action) - static_cast<int>(Action::GameSortFirst);
        if (sort >= 0 && sort < kGameSortCount)
        {
            uiSettings.gameSort = sort;
            SaveUISetting();
            ApplyLibraryOptions();
            m_gamesDirty = true;
            break;
        }
        if (action == Action::SetAddOnParams)
        {
            std::vector<PendingAddOnParam> params;
            params.swap(m_pendingAddOnParams);
            for (const PendingAddOnParam & param : params)
            {
                SetAddOnParam(param.index, param.name, param.value);
            }
            break;
        }
        const int addOn = static_cast<int>(action) - static_cast<int>(Action::AddOnFirst);
        if (addOn >= 0 && static_cast<int>(action) < static_cast<int>(Action::RecentFileFirst))
        {
            ToggleAddOn(static_cast<size_t>(addOn));
            break;
        }
        const size_t recent = static_cast<size_t>(static_cast<int>(action) - static_cast<int>(Action::RecentFileFirst));
        if (static_cast<int>(action) >= static_cast<int>(Action::RecentFileFirst) && recent < m_library.RecentFiles().size())
        {
            OpenGame(m_library.RecentFiles()[recent]);
        }
        break;
    }
    }
}

std::string MainWindow::ShortcutLabel(Action action) const
{
    for (const HotkeyAction & hotkey : kHotkeyActions)
    {
        if (hotkey.action == action)
        {
            return Hotkeys::Get(hotkey.id).Label();
        }
    }
    return {};
}

void MainWindow::BindEvents()
{
    const auto onClick = [this](const char * id, Action action) {
        UiEvents::Listen(m_document->GetElementById(id), "click", [this, action](Rml::Event &) { Post(action); });
    };
    onClick("games-details-toggle", Action::ToggleGameDetails);
    for (const auto & [id, action] : {std::pair{"details-configure", Action::ConfigureSelectedGame}, std::pair{"details-play", Action::PlaySelectedGame}})
    {
        Rml::Element * button = m_document->GetElementById(id);
        UiEvents::Listen(button, "click", [this, button, action = action](Rml::Event &) {
            if (!button->IsClassSet("locked"))
            {
                Post(action);
            }
        });
    }
    onClick("card-information", Action::ToggleCardInformation);
    onClick("view-grid", Action::ShowGridView);
    onClick("view-list", Action::ShowListView);
    onClick("play-time", Action::TogglePlayTime);
    onClick("card-title", Action::ToggleCardTitle);
    onClick("fit-to-width", Action::ToggleFitToWidth);
    UiEvents::Listen(m_document->GetElementById("icon-size-slider"), "change", [this](Rml::Event & event) {
        m_pendingIconSize = std::clamp(static_cast<int>(std::lround(event.GetParameter<float>("value", 0.0f))), kGameIconMin, kGameIconMax);
    });
    for (const char * id : {"games-sort", "docked-mode", "scaling-filter", "speed-settings", "profile", "details-folders", "cheats-menu"})
    {
        Rml::Element * select = m_document->GetElementById(id);
        UiEvents::Listen(select, "click", [this, select](Rml::Event &) {
            if (select == m_gameMenu->Origin())
            {
                m_gameMenu->Close();
            }
            else if (!select->IsClassSet("locked"))
            {
                m_pendingSelectMenu = select;
            }
        });
    }
    m_volume = std::make_unique<VolumeControl>(m_document->GetElementById("volume"), [this] {
        m_session.FlushSettings();
        UpdateStatusWidgets();
    });
    // The audio badge forces stereo or gives the 5.1 back; the choice is kept for every game.
    UiEvents::Listen(m_document->GetElementById("audio-surround"), "click", [this](Rml::Event & event) {
        if (!event.GetCurrentElement()->IsClassSet("switchable"))
        {
            return;
        }
        SettingsStore & store = SettingsStore::GetInstance();
        const bool surround = store.GetInt(NXOsSetting::SystemAudioMode) == static_cast<int>(AudioMode::Surround);
        store.SetInt(NXOsSetting::SystemAudioMode, static_cast<int>(surround ? AudioMode::Stereo : AudioMode::Surround));
        m_session.FlushSettings();
        // The badge follows the output once it has switched, a tenth of a second later: look
        // again soon rather than at the next second.
        m_lastStatusUpdate = SDL_GetTicks() - kStatusIntervalMs + kAudioSwitchMs;
    });
    UiEvents::Listen(m_document->GetElementById("games-list-header"), "click", [this](Rml::Event & event) {
        const int sort = event.GetTargetElement()->GetAttribute<int>("data-sort", -1);
        if (std::find(std::begin(kOfferedSorts), std::end(kOfferedSorts), sort) != std::end(kOfferedSorts))
        {
            Post(static_cast<Action>(static_cast<int>(Action::GameSortFirst) + sort));
        }
    });
    UiEvents::Listen(m_document->GetElementById("loading-continue"), "click", [this](Rml::Event &) {
        if (m_session.IsValid() && m_loadingScreen->RequestContinue())
        {
            m_session.Modules().Video().ContinueShadersInBackground();
        }
    });
    onClick("title-settings", Action::OpenSettings);
    onClick("title-controllers", Action::ConfigureControllers);
    onClick("title-restart", Action::Restart);
    onClick("title-logo", Action::CopyVersion);
    onClick("title-name", Action::CopyVersion);
    onClick("title-version", Action::CopyVersion);
    onClick("title-pause", Action::PauseOrContinue);
    onClick("title-stop", Action::Stop);
    onClick("window-close", Action::Exit);
    UiEvents::Listen(m_document->GetElementById("games-search"), "change", [this](Rml::Event & event) {
        m_gameSearch = event.GetParameter<Rml::String>("value", "");
        m_gamesDirty = true;
        if (Rml::Element * field = event.GetCurrentElement()->GetParentNode())
        {
            field->SetClass("filled", !m_gameSearch.empty());
        }
    });
    // The cross, or Escape in the field, empties the search and keeps the field focused.
    auto clearSearch = [this] {
        if (Rml::Element * search = m_document->GetElementById("games-search"))
        {
            search->SetAttribute("value", Rml::String());
            search->GetParentNode()->SetClass("filled", false);
            search->Focus();
        }
        m_gameSearch.clear();
        m_gamesDirty = true;
    };
    UiEvents::Listen(m_document->GetElementById("games-search-clear"), "click", [clearSearch](Rml::Event &) { clearSearch(); });
    UiEvents::Listen(m_document->GetElementById("games-search"), "keydown", [clearSearch](Rml::Event & event) {
        if (event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_ESCAPE)
        {
            clearSearch();
        }
    });
    UiEvents::Listen(m_document->GetElementById("games-grid"), "click", [this](Rml::Event & event) {
        if (UiEvents::ClosestWithClass(event.GetTargetElement(), "games-empty-add-dir") != nullptr)
        {
            Post(Action::OpenGameDirectories);
            return;
        }
        SelectGame(UiEvents::ClosestWithClass(event.GetTargetElement(), "rom-game"));
        if (m_selectedGame != nullptr && UiEvents::ClosestWithClass(event.GetTargetElement(), "row-play") != nullptr)
        {
            Post(Action::PlaySelectedGame);
        }
        Rml::Element * button = UiEvents::ClosestWithClass(event.GetTargetElement(), "rom-more");
        if (button != nullptr && button == m_gameMenu->Origin())
        {
            m_gameMenu->Close();
        }
        else if (button != nullptr)
        {
            m_pendingGameMenu = button;
            m_gameMenuPoint.reset();
        }
    });
    UiEvents::Listen(m_document->GetElementById("games-grid"), "mousedown", [this](Rml::Event & event) {
        Rml::Element * game = UiEvents::ClosestWithClass(event.GetTargetElement(), "rom-game");
        if (game != nullptr && event.GetParameter<int>("button", 0) == 1)
        {
            SelectGame(game);
            m_pendingGameMenu = game;
            m_gameMenuPoint = Rml::Vector2f(event.GetParameter<float>("mouse_x", 0.0f), event.GetParameter<float>("mouse_y", 0.0f));
        }
    });
    UiEvents::Listen(m_document->GetElementById("games-grid"), "dblclick", [this](Rml::Event & event) {
        if (UiEvents::ClosestWithClass(event.GetTargetElement(), "rom-more") != nullptr ||
            UiEvents::ClosestWithClass(event.GetTargetElement(), "row-play") != nullptr)
        {
            return;
        }
        Rml::Element * card = UiEvents::ClosestWithClass(event.GetTargetElement(), "rom-game");
        const size_t index = card != nullptr ? static_cast<size_t>(card->GetAttribute<int>("data-game", -1)) : m_games.size();
        if (index < m_games.size())
        {
            OpenGame(m_games[index].path);
        }
    });
    UiEvents::Listen(m_document->GetElementById("window-minimise"), "click", [this](Rml::Event &) { m_window.Minimise(); });
    UiEvents::Listen(m_document->GetElementById("window-maximise"), "click", [this](Rml::Event &) { m_window.SetMaximised(!m_window.IsMaximised()); });

    Rml::Element * titleBar = m_document->GetElementById("title-bar");
    UiEvents::Listen(titleBar, "dblclick", [this, titleBar](Rml::Event & event) {
        for (Rml::Element * element = event.GetTargetElement(); element != nullptr && element != titleBar; element = element->GetParentNode())
        {
            if (element->HasAttribute("data-window"))
            {
                return;
            }
        }
        m_window.TitleBarDoubleClicked();
    });
}

void MainWindow::RebuildMenu()
{
    const bool running = m_session.IsRunning();
    const auto phase = m_session.CurrentPhase();
    const bool playing = running && (phase == EmulatorSession::Phase::Running || phase == EmulatorSession::Phase::Paused);
    const bool canStop = running || !m_pendingGame.empty();
    const auto action = [this](Action id, std::string label, bool enabled = true) {
        return MenuItem::Action(static_cast<int>(id), std::move(label), ShortcutLabel(id), enabled);
    };
    const auto check = [this](Action id, std::string label, bool checked) {
        return MenuItem::Check(static_cast<int>(id), std::move(label), checked, ShortcutLabel(id));
    };

    std::vector<MenuItem> file;
    file.push_back(action(Action::LoadFile, Tr("&Load File")));
    if (!m_library.RecentFiles().empty())
    {
        std::vector<MenuItem> recent;
        for (size_t i = 0; i < m_library.RecentFiles().size(); i++)
        {
            recent.push_back(MenuItem::Action(static_cast<int>(Action::RecentFileFirst) + static_cast<int>(i), std::to_string(i + 1) + " " + FileName(m_library.RecentFiles()[i])));
        }
        file.push_back(MenuItem::Submenu(Tr("&Recent File"), std::move(recent)));
    }
    file.push_back(MenuItem::Separator());
    file.push_back(MenuItem::Submenu(Tr("Open &NXEmu Folders"), {
                                                                action(Action::OpenAppDirectory, Tr("&App Directory")),
                                                                action(Action::OpenLogDirectory, Tr("&Log Folder")),
                                                                action(Action::OpenCrashDirectory, Tr("&Crash Reports")),
                                                            }));
    file.push_back(MenuItem::Separator());
    file.push_back(action(Action::OpenSettings, Tr("&Settings")));
    file.push_back(action(Action::ConfigureControllers, Tr("Controllers"), m_session.IsValid()));
    file.push_back(MenuItem::Separator());
    file.push_back(action(Action::InstallFirmware, Tr("Install &Firmware"), !running));
    file.push_back(MenuItem::Separator());
    file.push_back(action(Action::Exit, Tr("E&xit")));

    std::vector<MenuItem> menus;
    menus.push_back(MenuItem::Submenu(Tr("&File"), std::move(file)));

    // Keep the menu positions stable when a game starts or stops.
    std::vector<MenuItem> emulation = {
        action(Action::PauseOrContinue, m_session.IsPaused() ? Tr("Continue") : Tr("Pause")),
        action(Action::Stop, Tr("&Stop")),
        action(Action::Restart, Tr("Restart")),
    };
    for (MenuItem & item : emulation)
    {
        item.enabled = item.id == static_cast<int>(Action::Stop) ? canStop : playing;
    }

    MenuItem cheats = MenuItem::Submenu(Tr("Cheats"), CheatMenuItems(true));
    cheats.enabled = playing;
    emulation.push_back(std::move(cheats));
    emulation.push_back(check(Action::ToggleEmulationControls, Tr("Show emulation controls"), uiSettings.showEmulationControls));
    emulation.push_back(MenuItem::Separator());
    const SpeedMode speedMode = CurrentSpeedMode();
    const auto speedChoice = [&](Action id, std::string label, SpeedMode mode, std::string hint) {
        MenuItem item = MenuItem::Choice(static_cast<int>(id), std::move(label), speedMode == mode);
        item.enabled = playing;
        item.hint = std::move(hint);
        return item;
    };
    MenuItem speed = MenuItem::Submenu(Tr("&Speed"), {
        speedChoice(Action::SpeedLimited, Tr("Limited"), SpeedMode::Limited, Tr("Runs at the speed of the console.")),
        speedChoice(Action::SpeedUnlocked, Tr("Unlocked"), SpeedMode::Unlocked, Tr("Runs as fast as it can, shown at the VSync setting.")),
        speedChoice(Action::SpeedUncapped, Tr("Unlocked, no VSync"), SpeedMode::Uncapped, Tr("Runs and shows as fast as it can, to compare speeds. The picture can tear.")),
    });
    speed.tag = ShortcutLabel(Action::ToggleSpeedLimit); // the shortcut steps through them
    emulation.push_back(std::move(speed));
    emulation.push_back(check(Action::ToggleAirplaneMode, Tr("Airplane mode"), SettingsStore::GetInstance().GetBool(NXOsSetting::AirplaneMode)));

    // Fullscreen and the hidden interface are for a game: without one, the
    // menu says how the next starts.
    emulation.push_back(MenuItem::Separator());
    emulation.push_back(action(Action::ToggleFullscreen, Tr("&Fullscreen"), running));
    emulation.push_back(action(Action::ToggleHideUi, m_hideUi ? Tr("Show &UI") : Tr("Hide &UI"), running));
    emulation.push_back(MenuItem::Submenu(Tr("Window size"), {
        action(Action::ResetWindowSize720p, "720p"),
        action(Action::ResetWindowSize900p, "900p"),
        action(Action::ResetWindowSize1080p, "1080p"),
    }));
    emulation.push_back(MenuItem::Separator());
    emulation.push_back(check(Action::TogglePerformance, Tr("Show performance"), uiSettings.showPerformance));
    emulation.push_back(MenuItem::Separator());
    emulation.push_back(check(Action::ToggleStartGamesInFullscreen, Tr("Start games in fullscreen"), uiSettings.startGamesInFullscreen));
    emulation.push_back(check(Action::ToggleStartGamesWithUiHidden, Tr("Start games with UI hidden"), uiSettings.startGamesWithUiHidden));
    menus.push_back(MenuItem::Submenu(Tr("&Emulation"), std::move(emulation)));

    menus.push_back(MenuItem::Submenu(Tr("&Help"), {
                                                   action(Action::OpenDiscord, Tr("&Discord")),
                                                   action(Action::OpenReportIssues, Tr("&Report Issues")),
                                                   MenuItem::Separator(),
                                                   action(Action::OpenAbout, Tr("&About NXEmu")),
                                               }));
    m_menuBar->SetMenus(menus);
}

void MainWindow::AddGames(std::vector<FoundGame> found)
{
    std::vector<GameEntry> & games = m_rescanning ? m_nextGames : m_games;
    for (FoundGame & entry : found)
    {
        if (!entry.icon.empty())
        {
            entry.game.icon = m_window.Renderer().AddMemoryImage(std::move(entry.icon));
        }
        const std::vector<GameEntry>::iterator existing = std::find_if(games.begin(), games.end(), [&entry](const GameEntry & game) {
            return game.path == entry.game.path && game.programId == entry.game.programId;
        });
        if (existing == games.end())
        {
            games.push_back(std::move(entry.game));
            continue;
        }
        ReleaseIcons({*existing});
        *existing = std::move(entry.game);
    }
    if (m_rescanning)
    {
        return;
    }
    std::stable_sort(m_games.begin(), m_games.end(), [](const GameEntry & left, const GameEntry & right) {
        return std::forward_as_tuple(Folded(left.title), left.path) < std::forward_as_tuple(Folded(right.title), right.path);
    });
    m_selectedGame = nullptr;
    m_gamesDirty = true;
    m_detailsDirty = true;
}

void MainWindow::RescanGames()
{
    ReleaseIcons(m_nextGames);
    m_nextGames.clear();
    m_rescanning = !m_games.empty();
    m_library.StartScan(m_session.Modules());
    WatchGameDirectories();
    m_gamesDirty = true;
}

void MainWindow::WatchGameDirectories()
{
    std::vector<GameDirectoryWatcher::Directory> directories;
    for (const std::string & directory : m_library.Directories())
    {
        directories.push_back({directory, m_library.ScanSubfolders(directory)});
    }
    m_watcher.SetDirectories(std::move(directories));
}

void MainWindow::FinishRescan()
{
    m_rescanning = false;
    if (!m_library.ScanCompleted())
    {
        ReleaseIcons(m_nextGames);
        m_nextGames.clear();
        return;
    }
    std::stable_sort(m_nextGames.begin(), m_nextGames.end(), [](const GameEntry & left, const GameEntry & right) {
        return std::forward_as_tuple(Folded(left.title), left.path) < std::forward_as_tuple(Folded(right.title), right.path);
    });
    const auto same = [](const GameEntry & left, const GameEntry & right) {
        return left.path == right.path && left.programId == right.programId && left.title == right.title && left.version == right.version &&
               left.publisher == right.publisher && left.size == right.size && left.icon.empty() == right.icon.empty();
    };
    if (std::equal(m_games.begin(), m_games.end(), m_nextGames.begin(), m_nextGames.end(), same))
    {
        ReleaseIcons(m_nextGames);
    }
    else
    {
        ReleaseIcons(m_games);
        m_games.swap(m_nextGames);
        m_selectedGame = nullptr;
        m_gamesDirty = true;
        m_detailsDirty = true;
    }
    m_nextGames.clear();
}

void MainWindow::ReleaseIcons(const std::vector<GameEntry> & games)
{
    for (const GameEntry & game : games)
    {
        if (!game.icon.empty())
        {
            m_loadedIcons.erase(game.icon);
            if (!m_loadingScreen->KeepLibraryIcon(game.icon))
            {
                m_window.Renderer().RemoveMemoryImage(game.icon);
            }
        }
    }
}

void MainWindow::UpdateScanIndicator()
{
    Rml::Element * indicator = m_document->GetElementById("games-scan-indicator");
    Rml::Element * fill = m_document->GetElementById("games-scan-fill");
    if (indicator == nullptr || fill == nullptr)
    {
        return;
    }
    const uint64_t now = SDL_GetTicks();
    const float elapsed = static_cast<float>(now - m_scanIndicatorTime) / 1000.0f;
    m_scanIndicatorTime = now;
    if (!m_library.ReadingGames())
    {
        indicator->SetClass("active", false);
        m_scanReadingSince = 0;
        m_scanIndicatorShown = 0.0f;
        return;
    }
    if (m_scanReadingSince == 0)
    {
        m_scanReadingSince = now;
    }
    indicator->SetClass("active", now - m_scanReadingSince >= kScanIndicatorDelayMs);
    const uint32_t total = m_library.FilesTotal();
    const float target = total != 0 ? (static_cast<float>(m_library.FilesStarted()) - (1.0f - kScanStepShare)) / static_cast<float>(total) : 0.0f;
    if (target > m_scanIndicatorShown)
    {
        m_scanIndicatorShown += (target - m_scanIndicatorShown) * (1.0f - std::exp(-elapsed / kScanEaseSeconds));
    }
    fill->SetProperty(Rml::PropertyId::Width, Rml::Property(m_scanIndicatorShown * 100.0f, Rml::Unit::PERCENT));
}

void MainWindow::RenderGames()
{
    m_gamesDirty = false;
    Rml::Element * grid = m_document->GetElementById("games-grid");
    if (grid == nullptr)
    {
        return;
    }
    m_gameMenu->Close();
    m_pendingGameMenu = nullptr;
    m_selectedGame = nullptr;

    const std::string search = Folded(m_gameSearch);
    std::vector<size_t> shown;
    for (size_t i = 0; i < m_games.size(); i++)
    {
        if (search.empty() || Folded(m_games[i].title).find(search) != std::string::npos || Folded(m_games[i].publisher).find(search) != std::string::npos)
        {
            shown.push_back(i);
        }
    }
    const int sort = GameSort();
    if (sort == kSortByPublisher)
    {
        std::stable_sort(shown.begin(), shown.end(), [this](size_t left, size_t right) { return Folded(m_games[left].publisher) < Folded(m_games[right].publisher); });
    }
    else if (sort == kSortByRecentlyPlayed)
    {
        const std::vector<std::string> & recent = m_library.RecentFiles();
        const auto rank = [this, &recent](size_t game) { return std::find(recent.begin(), recent.end(), m_games[game].path) - recent.begin(); };
        std::stable_sort(shown.begin(), shown.end(), [&rank](size_t left, size_t right) { return rank(left) < rank(right); });
        std::stable_sort(shown.begin(), shown.end(), [this](size_t left, size_t right) {
            return m_playTime.Of(m_games[left].programId).lastPlayed > m_playTime.Of(m_games[right].programId).lastPlayed;
        });
    }
    else if (sort == kSortByPlayTime)
    {
        std::stable_sort(shown.begin(), shown.end(), [this](size_t left, size_t right) {
            return m_playTime.Of(m_games[left].programId).seconds > m_playTime.Of(m_games[right].programId).seconds;
        });
    }
    else if (sort == kSortBySize)
    {
        std::stable_sort(shown.begin(), shown.end(), [this](size_t left, size_t right) { return m_games[left].size > m_games[right].size; });
    }

    std::string count = TrCount("%n game", "%n games", m_games.size());
    if (shown.size() != m_games.size())
    {
        count = Tr("%1 of %2", {std::to_string(shown.size()), count});
    }
    SetText("games-count", count);

    m_shownGames = std::move(shown);
    m_shownDirty = true;
    grid->SetClass("empty", m_shownGames.empty());
    if (m_games.empty() && m_library.Scanning() && !m_library.Directories().empty())
    {
        grid->SetInnerRML("");
        return;
    }
    if (m_shownGames.empty())
    {
        const auto message = [](const std::string & text, const std::string & action = {}) {
            std::string rml = "<div class=\"games-empty\"><img class=\"empty-state-icon\" src=\"images/gamepad.png\" /><div>" +
                              Rml::StringUtilities::EncodeRml(text) + "</div>";
            if (!action.empty())
            {
                rml += "<div class=\"games-empty-action\"><span class=\"link games-empty-add-dir\">" +
                       Rml::StringUtilities::EncodeRml(action) + "</span></div>";
            }
            return rml + "</div>";
        };
        grid->SetInnerRML(!m_games.empty()                  ? message(Tr("No game matches your search."))
                          : m_library.Directories().empty() ? message(Tr("No game directory configured yet."), Tr("Add a game directory"))
                                                            : message(Tr("No games found in your game directories.")));
        return;
    }
    RenderVisibleGames();
}

void MainWindow::RenderVisibleGames()
{
    Rml::Element * grid = m_document->GetElementById("games-grid");
    if (grid == nullptr || m_shownGames.empty())
    {
        return;
    }
    const bool list = grid->IsClassSet("list");
    float rowHeight = m_gameRowHeight;
    if (Rml::Element * item = grid->QuerySelector(".rom-game"))
    {
        const float height = item->GetOffsetHeight() + item->GetBox().GetEdge(Rml::BoxArea::Margin, Rml::BoxEdge::Bottom);
        rowHeight = height > 0.0f ? height : rowHeight;
    }
    const float cardsWidth = grid->GetClientWidth() - GridPadding(grid);
    const size_t columns = list ? 1 : static_cast<size_t>(std::max(cardsWidth / CardStep(), 1.0f));
    const size_t rows = (m_shownGames.size() + columns - 1) / columns;
    size_t firstInSight = 0;
    size_t lastInSight = std::min<size_t>(rows, kUnmeasuredRows);
    if (rowHeight > 0.0f)
    {
        firstInSight = std::min(static_cast<size_t>(grid->GetScrollTop() / rowHeight), rows);
        lastInSight = std::min(static_cast<size_t>(std::ceil((grid->GetScrollTop() + grid->GetClientHeight()) / rowHeight)), rows);
    }
    const size_t margin = std::max<size_t>((lastInSight - firstInSight) / 2, kMinMarginRows);
    const size_t firstRow = firstInSight > margin ? firstInSight - margin : 0;
    const size_t lastRow = std::min(lastInSight + margin, rows);
    // Same games in the same columns: the rows kept stay, only those coming into or out of sight change
    const bool sameColumns = !m_shownDirty && columns == m_gameColumns;
    const bool sameLayout = sameColumns && rowHeight == m_gameRowHeight;
    if (sameLayout && firstRow == m_firstGameRow && lastRow == m_lastGameRow)
    {
        return;
    }
    const size_t count = m_shownGames.size();
    const auto itemsRml = [this, list, columns, count, firstInSight, lastInSight](size_t fromRow, size_t toRow) {
        std::string rml;
        for (size_t position = fromRow * columns; position < std::min(toRow * columns, count); position++)
        {
            // A cover in sight is shown at once, never as an empty frame first.
            m_iconNow = position >= firstInSight * columns && position < lastInSight * columns;
            rml += list ? ListRowRml(m_shownGames[position], position + 1) : CardRml(m_shownGames[position]);
        }
        m_iconNow = false;
        return rml;
    };
    const auto spacerHeight = [rowHeight](size_t spacerRows) { return Rml::Property(static_cast<float>(spacerRows) * rowHeight, Rml::Unit::PX); };

    m_gameMenu->Close();
    m_pendingGameMenu = nullptr;

    Rml::Element * above = grid->GetFirstChild();
    Rml::Element * below = grid->GetLastChild();
    if (sameColumns && firstRow < m_lastGameRow && lastRow > m_firstGameRow && above != below && above->IsClassSet("games-spacer") &&
        below->IsClassSet("games-spacer"))
    {
        const auto drop = [grid, columns, count](size_t fromRow, size_t toRow, bool atStart) {
            for (size_t dropped = std::min(toRow * columns, count) - fromRow * columns; dropped > 0; dropped--)
            {
                grid->RemoveChild(grid->GetChild(atStart ? 1 : grid->GetNumChildren() - 2));
            }
        };
        const auto add = [this, grid](const std::string & rml, Rml::Element * before) {
            Rml::ElementPtr holder = m_document->CreateElement("div");
            holder->SetInnerRML(rml);
            while (holder->GetNumChildren() > 0)
            {
                SizeCard(grid->InsertBefore(holder->RemoveChild(holder->GetFirstChild()), before), m_appliedIconSize);
            }
        };
        if (firstRow > m_firstGameRow)
        {
            drop(m_firstGameRow, firstRow, true);
        }
        if (lastRow < m_lastGameRow)
        {
            drop(lastRow, m_lastGameRow, false);
        }
        if (firstRow < m_firstGameRow)
        {
            add(itemsRml(firstRow, m_firstGameRow), grid->GetChild(1));
        }
        if (lastRow > m_lastGameRow)
        {
            add(itemsRml(m_lastGameRow, lastRow), below);
        }
        above->SetProperty(Rml::PropertyId::Height, spacerHeight(firstRow));
        below->SetProperty(Rml::PropertyId::Height, spacerHeight(rows - lastRow));
    }
    else
    {
        grid->SetInnerRML("<div class=\"games-spacer\"/>" + itemsRml(firstRow, lastRow) + "<div class=\"games-spacer\"/>");
        grid->GetFirstChild()->SetProperty(Rml::PropertyId::Height, spacerHeight(firstRow));
        grid->GetLastChild()->SetProperty(Rml::PropertyId::Height, spacerHeight(rows - lastRow));
        ApplyIconSize();
    }
    m_shownDirty = false;
    m_gameColumns = columns;
    m_gameRowHeight = rowHeight;
    m_firstGameRow = firstRow;
    m_lastGameRow = lastRow;
    m_selectedGame = grid->QuerySelector(".rom-game.selected");
    ReleaseUnusedIcons(2 * (std::min(lastRow * columns, count) - firstRow * columns));
}

std::string MainWindow::IconRml(const std::string & icon)
{
    if (icon.empty())
    {
        return {};
    }
    if (const auto loaded = m_loadedIcons.find(icon); loaded != m_loadedIcons.end() || m_iconNow)
    {
        m_loadedIcons[icon] = ++m_iconUse;
        return "<img src=\"" + Rml::StringUtilities::EncodeRml(icon) + "\"/>";
    }
    m_iconsPending = true;
    return "<img data-icon=\"" + Rml::StringUtilities::EncodeRml(icon) + "\"/>";
}

void MainWindow::LoadPendingIcons()
{
    Rml::Element * grid = m_iconsPending ? m_document->GetElementById("games-grid") : nullptr;
    if (grid == nullptr)
    {
        return;
    }
    Rml::ElementList pending;
    grid->QuerySelectorAll(pending, "img[data-icon]");
    const float top = grid->GetAbsoluteOffset(Rml::BoxArea::Border).y;
    const float bottom = top + grid->GetClientHeight();
    const auto inSight = std::stable_partition(pending.begin(), pending.end(), [top, bottom](Rml::Element * image) {
        const float y = image->GetAbsoluteOffset(Rml::BoxArea::Border).y;
        return y + image->GetOffsetHeight() > top && y < bottom;
    });
    // The covers in sight all come in this frame, so none shows empty first; the
    // ones kept ready out of sight come a few at a time.
    const size_t load = static_cast<size_t>(inSight - pending.begin()) + kIconsPerFrame;
    m_iconsPending = pending.size() > load;
    for (size_t i = 0; i < pending.size() && i < load; i++)
    {
        const std::string icon = pending[i]->GetAttribute<Rml::String>("data-icon", "");
        pending[i]->RemoveAttribute("data-icon");
        pending[i]->SetAttribute("src", icon);
        m_loadedIcons[icon] = ++m_iconUse;
    }
}

void MainWindow::ReleaseUnusedIcons(size_t inUse)
{
    const size_t kept = std::max(kMaxLoadedIcons, inUse);
    if (m_loadedIcons.size() <= kept)
    {
        return;
    }
    std::vector<std::pair<uint64_t, std::string>> byUse;
    for (const auto & [icon, use] : m_loadedIcons)
    {
        byUse.emplace_back(use, icon);
    }
    std::sort(byUse.begin(), byUse.end());
    byUse.resize(byUse.size() - kept);
    for (const auto & [use, icon] : byUse)
    {
        Rml::ReleaseTexture(icon);
        m_loadedIcons.erase(icon);
    }
}

std::string MainWindow::CardRml(size_t index)
{
    const GameEntry & game = m_games[index];
    const bool selected = game.path == m_selectedPath && game.programId == m_selectedProgramId;
    std::string rml = std::string("<div class=\"rom-game rom-card") + (selected ? " selected" : "") + "\" data-game=\"" + std::to_string(index) +
                      "\"><div class=\"rom-art\" data-title-delay=\"" + std::to_string(kCoverTitleDelayMs) + "\" title=\"" +
                      Rml::StringUtilities::EncodeRml(game.title) + "\">";
    rml += IconRml(game.icon);
    if (game.icon.empty())
    {
        rml += "<div class=\"rom-art-name\"><div>" + Rml::StringUtilities::EncodeRml(game.title) + "</div></div>";
    }
    const std::string played = PlayTime::Duration(m_playTime.Of(game.programId).seconds);
    if (!played.empty())
    {
        rml += "<div class=\"rom-played\"><img src=\"images/clock.png\"/><div>" + Rml::StringUtilities::EncodeRml(played) + "</div></div>";
    }
    std::string details;
    if (!game.version.empty())
    {
        details += "<div class=\"rom-chip rom-version\"><img src=\"images/gear.png\"/><div>v" + Rml::StringUtilities::EncodeRml(game.version) + "</div></div>";
    }
    if (!game.version.empty() && !game.publisher.empty())
    {
        details += "<div class=\"rom-chip-rule\"/>";
    }
    if (!game.publisher.empty())
    {
        details += "<div class=\"rom-chip rom-publisher\"><img src=\"images/building.png\"/><div>" + Rml::StringUtilities::EncodeRml(TrUpper(game.publisher)) + "</div></div>";
    }
    rml += "</div><div class=\"rom-info\"><div class=\"rom-title\">" + Rml::StringUtilities::EncodeRml(game.title) + "</div>" +
           (details.empty() ? std::string() : "<div class=\"rom-details\">" + details + "</div>") + "</div></div>";
    return rml;
}

std::string MainWindow::ListRowRml(size_t index, size_t number)
{
    const GameEntry & game = m_games[index];
    const bool selected = game.path == m_selectedPath && game.programId == m_selectedProgramId;
    const PlayTime::Record played = m_playTime.Of(game.programId);
    const std::string format = FileFormat(game.path);
    const char * kind = format.find("XCI") != std::string::npos ? " xci" : format.find("NSP") != std::string::npos ? " nsp" : "";
    const auto cell = [](const char * name, const std::string & text) {
        return std::string("<div class=\"col-") + name + "\">" + Rml::StringUtilities::EncodeRml(text) + "</div>";
    };
    std::string rml = std::string("<div class=\"rom-game rom-row") + (selected ? " selected" : "") + "\" data-game=\"" + std::to_string(index) + "\">" +
                      cell("number", std::to_string(number)) + "<div class=\"col-cover\">";
    rml += IconRml(game.icon);
    rml += "</div>" + cell("game", game.title) + cell("publisher", game.publisher) + cell("version", game.version.empty() ? std::string() : "v" + game.version) +
           cell("last", played.lastPlayed != 0 ? PlayTime::Ago(played.lastPlayed) : Tr("Never")) + cell("time", PlayTime::Duration(played.seconds)) +
           "<div class=\"col-format\">" +
           (format.empty() ? std::string() : "<div class=\"format-badge" + std::string(kind) + "\">" + Rml::StringUtilities::EncodeRml(format) + "</div>") + "</div>" +
           cell("size", FileSize(game.size)) + "<div class=\"col-actions\"><div class=\"row-play\"><img src=\"images/play.png\"/><div>" +
           Rml::StringUtilities::EncodeRml(Tr("Play")) + "</div></div><div class=\"rom-more\" title=\"" + Rml::StringUtilities::EncodeRml(Tr("More actions")) +
           "\"><div class=\"rom-dot\"/><div class=\"rom-dot\"/><div class=\"rom-dot\"/></div></div></div>";
    return rml;
}

void MainWindow::ApplyLibraryOptions()
{
    const bool information = uiSettings.showCardInformation;
    const bool playTime = uiSettings.showPlayTime;
    const bool list = uiSettings.gameListView;
    const bool title = uiSettings.showCardTitle;
    if (Rml::Element * grid = m_document->GetElementById("games-grid"))
    {
        grid->SetClass("list", list);
        grid->SetClass("no-details", !information);
        grid->SetClass("no-play-time", !playTime);
        grid->SetClass("no-title", !title);
    }
    if (Rml::Element * slider = m_document->GetElementById("icon-size-slider"))
    {
        const Rml::String value = std::to_string(m_iconSize);
        if (slider->GetAttribute<Rml::String>("value", "") != value)
        {
            slider->SetAttribute("value", value);
        }
    }
    const auto setClass = [this](const char * id, const char * name, bool set) {
        if (Rml::Element * element = m_document->GetElementById(id))
        {
            element->SetClass(name, set);
        }
    };
    setClass("fit-to-width", "on", uiSettings.fitCardsToWidth);
    setClass("card-title", "on", title);
    setClass("card-information", "on", information);
    setClass("play-time", "on", playTime);
    setClass("view-grid", "active", !list);
    setClass("view-list", "active", list);
    setClass("games-details-toggle", "active", uiSettings.showGameDetails);
    setClass("rom-browser-panel", "details-open", uiSettings.showGameDetails);
    setClass("games-list-header", "shown", list);
    if (Rml::Element * header = m_document->GetElementById("games-list-header"))
    {
        for (int i = 0; i < header->GetNumChildren(); i++)
        {
            Rml::Element * heading = header->GetChild(i);
            heading->SetClass("sorted", heading->GetAttribute<int>("data-sort", -1) == GameSort());
        }
    }
    SetText("games-sort-text", Tr(kGameSorts[GameSort()]));
}

void MainWindow::LayoutList()
{
    Rml::Element * grid = m_document->GetElementById("games-grid");
    Rml::Element * header = m_document->GetElementById("games-list-header");
    Rml::Element * main = grid != nullptr ? grid->GetParentNode() : nullptr;
    if (header == nullptr || main == nullptr || !grid->IsClassSet("list"))
    {
        return;
    }
    const float width = grid->GetClientWidth() / m_document->GetContext()->GetDensityIndependentPixelRatio();
    for (const ListColumn & column : kOptionalListColumns)
    {
        main->SetClass(column.hiddenClass, width < column.minWidth);
    }
    const float scrollBar = std::max(grid->GetOffsetWidth() - grid->GetClientWidth(), 0.0f);
    if (scrollBar != m_listScrollBar)
    {
        m_listScrollBar = scrollBar;
        header->SetProperty(Rml::PropertyId::PaddingRight, Rml::Property(scrollBar, Rml::Unit::PX));
    }
}

void MainWindow::SaveIconSize()
{
    if (m_iconSizeChanged != 0)
    {
        m_iconSizeChanged = 0;
        uiSettings.gameIconSize = m_iconSize;
        SaveUISetting();
    }
}

void MainWindow::FitWindowToCards()
{
    int width = 0, height = 0;
    m_window.GetClientSize(width, height);
    Rml::Element * grid = m_document->GetElementById("games-grid");
    if (m_phase == EmulatorSession::Phase::Idle && grid != nullptr && !grid->IsClassSet("list") && grid->GetOffsetWidth() > 0.0f)
    {
        const float scrollbar = static_cast<float>(kScrollbarWidth) * m_document->GetContext()->GetDensityIndependentPixelRatio();
        const float cardsWidth = grid->GetOffsetWidth() - GridPadding(grid);
        const float around = static_cast<float>(width) * m_window.PixelScale() - cardsWidth;
        const float columns = std::max(std::round((cardsWidth - scrollbar) / CardStep()), 1.0f);
        width = static_cast<int>(std::ceil((around + columns * CardStep() + scrollbar + 1.0f) / m_window.PixelScale()));
    }
    m_window.SetClientSize(width, height);
    m_window.Centre();
}

void MainWindow::SetMenuRange(int id, int value)
{
    RunningGameSettings settings;
    if (id == kCasSharpnessRange) {
        const int filter = settings.GetInt(NXVideoSetting::GameScalingFilter);
        if (filter != static_cast<int>(ScalingFilter::AutoPerformance) &&
            filter != static_cast<int>(ScalingFilter::NearestNeighbor) &&
            filter != static_cast<int>(ScalingFilter::Bilinear) &&
            filter != static_cast<int>(ScalingFilter::CatmullRom) && filter != static_cast<int>(ScalingFilter::CatmullRomFast)) return;
        if (value == settings.GetInt(NXVideoSetting::CASSharpness)) return;
        settings.SetInt(NXVideoSetting::CASSharpness, std::clamp(value, 0, 100));
        m_session.FlushSettings();
        UpdateStatusWidgets();
        return;
    }

    if (id == kFilterSharpnessRange && value != (settings.GetInt(NXVideoSetting::GameScalingFilter) == static_cast<int>(ScalingFilter::FsrEasu) ? 0 : FsrSharpness::ToDisplay(settings.GetInt(NXVideoSetting::GameFSPSharpness))))
    {
        if (settings.GetInt(NXVideoSetting::GameScalingFilter) == static_cast<int>(ScalingFilter::FsrEasu))
            settings.SetInt(NXVideoSetting::GameScalingFilter, static_cast<int>(ScalingFilter::Fsr));
        settings.SetInt(NXVideoSetting::GameFSPSharpness, FsrSharpness::ToStored(value));
        m_session.FlushSettings();
        UpdateStatusWidgets();
    }
}

void MainWindow::ToggleSpeedSetting(const char * key)
{
    RunningGameSettings settings;
    const std::string_view setting = key;
    const auto api = static_cast<RendererBackend>(SettingsStore::GetInstance().GetInt(NXVideoSetting::GraphicsAPI));
    const bool reactive = settings.GetBool(NXVideoSetting::GameEnableReactiveFlushing);
    const bool background = settings.GetBool(NXVideoSetting::GameBackgroundGpuReadbacks);
    if ((setting == NXVideoSetting::GameBackgroundGpuReadbacks && !BackgroundGpuReadbacksSupported(api, reactive)) ||
        (setting == NXVideoSetting::GameSkipReadbackWait && !SkipReadbackWaitSupported(api, reactive, background, IsGpuReadbackExact(true))))
    {
        return;
    }
    settings.SetBool(key, !settings.GetBool(key));
    m_session.FlushSettings();
    UpdateStatusWidgets();
}

void MainWindow::SetDockedMode(bool docked)
{
    RunningGameSettings().SetInt(NXOsSetting::GameDockedMode, static_cast<int32_t>(docked ? DockedMode::Docked : DockedMode::Handheld));
    m_session.FlushSettings();
    UpdateStatusWidgets();
}

void MainWindow::RefreshProfiles()
{
    m_profiles = m_session.IsValid() ? UserProfiles::List(m_session.Modules().OperatingSystem()) : std::vector<UserProfile>();
    UpdateStatusWidgets();
}

void MainWindow::UpdateStatusWidgets()
{
    const RunningGameSettings settings;
    const bool docked = IsDocked();
    const auto & scale = kResolutionScales[ResolutionScale()];
    SetText("docked-text", docked ? Tr("Docked") : Tr("Handheld"));
    if (Rml::Element * icon = m_document->GetElementById("docked-icon"))
    {
        const char * image = docked ? "images/docked.png" : "images/handheld.png";
        if (icon->GetAttribute<Rml::String>("src", "") != image)
        {
            icon->SetAttribute("src", image);
        }
    }
    const auto selected = static_cast<ScalingFilter>(settings.GetInt(NXVideoSetting::GameScalingFilter));
    SetText("scaling-filter-text", selected == ScalingFilter::AutoPerformance ? Tr("Performance") :
        selected == ScalingFilter::AutoQuality ? Tr("Balanced") : Tr("Custom"));
    {
        const auto accuracy = static_cast<int32_t>(EffectiveGpuAccuracy(true));
        const auto choice = std::find_if(std::begin(kAccuracyChoices), std::end(kAccuracyChoices),
            [accuracy](const AccuracyChoice & item) { return item.value == accuracy; });
        const std::string label = choice == std::end(kAccuracyChoices) ? Tr("Automatic") : Tr(choice->label);
        SetText("speed-settings-text", label);
        const auto api = static_cast<RendererBackend>(SettingsStore::GetInstance().GetInt(NXVideoSetting::GraphicsAPI));
        const bool reactive = settings.GetBool(NXVideoSetting::GameEnableReactiveFlushing);
        const bool background = settings.GetBool(NXVideoSetting::GameBackgroundGpuReadbacks);
        const bool backgroundSupported = BackgroundGpuReadbacksSupported(api, reactive);
        const bool skipSupported = SkipReadbackWaitSupported(api, reactive, background, IsGpuReadbackExact(true));
        bool tuned = accuracy != static_cast<int32_t>(GpuAccuracy::Automatic);
        for (const auto & speed : kSpeedSettings)
        {
            const bool active = speed.action == Action::ToggleBackgroundReadbacks ? backgroundSupported
                                : speed.action == Action::ToggleSkipReadbackWait  ? skipSupported
                                                                                  : true;
            tuned = tuned || (active && settings.GetBool(speed.game) != SettingsStore::GetInstance().GetDefaultBool(speed.system));
        }
        if (Rml::Element * button = m_document->GetElementById("speed-settings"))
        {
            button->SetClass("absent", !TesterSettingsShown());
            button->SetClass("tuned", tuned);
            const std::string tooltip = (Tr("Accuracy") + " · " + label) + "\n" +
                                        Tr("They apply at once while a game runs: change them to compare the speed.") +
                                        (tuned ? "\n" + Tr("Changed from the defaults.") : std::string());
            if (button->GetAttribute<Rml::String>("title", "") != tooltip)
            {
                button->SetAttribute("title", tooltip);
            }
        }
    }
    const VideoPresentationMode previousMode = m_presentationState.mode;
    m_presentationState = CurrentPresentationState(m_session, settings);
    if (m_presentationState.mode != previousMode && m_gameMenu->IsOpen() && m_gameMenu->Origin() != nullptr &&
        m_gameMenu->Origin()->GetId() == "scaling-filter" && m_pendingSelectMenu == nullptr)
    {
        m_pendingSelectMenu = m_gameMenu->Origin();
    }
    // Only the arrow, to keep the bar short: the filter is in the hint and in the menu.
    SetText("scaling-mode", PresentationModeSymbol(m_presentationState.mode));
    if (auto* mode = m_document->GetElementById("scaling-mode")) {
        mode->SetClass("absent", m_presentationState.mode == VideoPresentationMode::Unknown);
        std::string detail;
        if (m_presentationState.mode != VideoPresentationMode::Unknown) {
            std::string label = Tr(PresentationModeLabel(m_presentationState.mode));
            if (m_presentationState.mode == VideoPresentationMode::Upscaling || m_presentationState.mode == VideoPresentationMode::Downscaling) {
                if (const auto filter = ShortScalingFilterLabel(m_presentationState.filter); !filter.empty()) label += " " + filter;
            }
            detail = label + " · " +
                std::to_string(m_presentationState.input_width) + " × " + std::to_string(m_presentationState.input_height) +
                " → " + std::to_string(m_presentationState.output_width) + " × " + std::to_string(m_presentationState.output_height);
            if (m_presentationState.layers > 1) detail += " (" + Tr("First layer") + ")";
        }
        mode->SetAttribute("title", detail);
    }

    SetText("docked-scale", "· " + std::string(scale.label));
    if (Rml::Element * scaleText = m_document->GetElementById("docked-scale"))
    {
        scaleText->SetClass("tuned", ResolutionScale() != static_cast<int>(ResolutionSetup::Res1X));
    }
    const bool hasResolution = m_presentationState.input_width && m_presentationState.input_height;
    SetText("resolution", hasResolution ? std::to_string(m_presentationState.input_width) + " × " +
        std::to_string(m_presentationState.input_height) : "");
    m_document->GetElementById("resolution")->SetClass("absent", !hasResolution);
    if (Rml::Element * select = m_document->GetElementById("docked-mode"))
    {
        const bool locked = m_session.IsRunning();
        const std::string hint = Tr("Console mode and resolution scale") + "\n" + Tr("Docked: on the television (1080p). Handheld: 720p.") + "\n" +
                                 Tr("Scale: higher values give a sharper picture but need more graphics power.") +
                                 (locked ? "\n" + Tr("The resolution scale cannot change while a game is running") : "");
        if (select->GetAttribute<Rml::String>("title", "") != hint)
        {
            select->SetAttribute("title", hint);
        }
    }
    if (Rml::Element * select = m_document->GetElementById("profile"))
    {
        const bool shown = m_profiles.size() > 1;
        m_document->SetClass("several-profiles", shown);
        if (shown)
        {
            SetText("profile-text", m_profiles[UserProfiles::Active(m_profiles.size())].name);
            const bool locked = m_session.IsRunning();
            select->SetClass("locked", locked);
            const std::string hint = locked ? Tr("The profile cannot change while a game is running") : Tr("The profile games start as: its saves are the ones used");
            if (select->GetAttribute<Rml::String>("title", "") != hint)
            {
                select->SetAttribute("title", hint);
            }
        }
    }
    if (m_volume != nullptr)
    {
        m_volume->Show();
    }
    UpdateSurroundBadge();
}

void MainWindow::UpdateSurroundBadge()
{
    Rml::Element * badge = m_document->GetElementById("audio-surround");
    if (badge == nullptr)
    {
        return;
    }
    // While a game plays: "5.1" green when the output plays the game's 5.1, "5.1 > Stereo"
    // with the stereo in green when the game offers 5.1 the output device cannot play, "Stereo"
    // grey for a stereo game, and "Stereo" red when the player forced stereo. Only "5.1" and
    // the red "Stereo" take a click.
    const AudioOutputStatus audio = m_session.IsValid() && m_session.IsRunning()
        ? m_session.Modules().Audio().OutputStatus() : AudioOutputStatus{};
    const bool playing = audio.outputChannels != 0 && audio.sourceChannels != 0;
    const bool surroundAllowed = audio.surroundAllowed;
    const bool gameSurround = surroundAllowed && audio.sourceChannels >= 6;
    const bool surround = gameSurround && audio.outputChannels >= 6;
    badge->SetClass("absent", !playing);
    badge->SetClass("plain", playing && surroundAllowed && !gameSurround);
    badge->SetClass("downmix", playing && gameSurround && !surround);
    badge->SetClass("forced", playing && !surroundAllowed);
    badge->SetClass("switchable", playing && (surround || !surroundAllowed));
    if (!playing)
    {
        return;
    }
    // A game's 5.1 that the output mixes down reads "5.1 > Stereo", the stereo heard in green.
    Rml::String label = surround ? "5.1" : "STEREO";
    if (gameSurround && !surround)
    {
        label = "<span class=\"surround-source\">5.1 &#8250;</span> " + label;
    }
    if (badge->GetInnerRML() != label)
    {
        badge->SetInnerRML(label);
    }
    const std::string hint = !surroundAllowed ? Tr("Stereo is forced. Click to allow surround.")
        : surround ? Tr("Surround: the output device plays 5.1 sound.") + "\n" + Tr("Click to force stereo.")
        : gameSurround ? Tr("Surround: the output device plays stereo only, so surround sound is mixed down to two channels.")
        : Tr("This game sends stereo sound.");
    if (badge->GetAttribute<Rml::String>("title", "") != hint)
    {
        badge->SetAttribute("title", hint);
    }
}

void MainWindow::ShowGameMenu(Rml::Element * origin)
{
    Rml::Element * card = UiEvents::ClosestWithClass(origin, "rom-game");
    const size_t index = card != nullptr ? static_cast<size_t>(card->GetAttribute<int>("data-game", -1)) : m_games.size();
    if (index >= m_games.size())
    {
        return;
    }
    m_menuGame = m_games[index].path;
    Rml::Element * popup = m_document->GetElementById("popup-menu");
    popup->SetClass("graphics-popup", false);
    popup->SetClass("status-popup", false);
    const uint64_t id = m_games[index].programId;
    std::error_code error;
    const bool cacheExists = id != 0 && std::filesystem::is_directory(GameCache::Directory(Common::FS::GetYuzuPath(Common::FS::YuzuPath::ShaderDir), id), error);
    const std::vector<MenuItem> items = {
        MenuItem::Action(static_cast<int>(Action::StartMenuGame), Tr("Start Game"),{},!m_shaderProfileDialog->Busy()),
        MenuItem::Action(static_cast<int>(Action::ConfigureMenuGame), Tr("Configure"), {}, m_settingsContext.CanConfigure(id)),
        MenuItem::Action(static_cast<int>(Action::ToggleGameDetails), uiSettings.showGameDetails ? Tr("Hide details") : Tr("Show details")),
        MenuItem::Submenu(Tr("Shaders"),{
            MenuItem::Action(static_cast<int>(Action::ImportMenuGameShaders),Tr("Import..."),{},!m_session.IsRunning() && m_pendingGame.empty() && !m_shaderProfileDialog->Busy()),
            MenuItem::Action(static_cast<int>(Action::ExportMenuGameShaders),Tr("Export..."),{},cacheExists && !m_session.IsRunning() && !m_shaderProfileDialog->Busy()),
            MenuItem::Action(static_cast<int>(Action::ClearMenuGameCache),Tr("Reset..."),{},cacheExists && !m_session.IsRunning() && !m_shaderProfileDialog->Busy()),
        }),
        MenuItem::Submenu(Tr("CPU code"),{
            MenuItem::Action(static_cast<int>(Action::ImportMenuGameRecipes),Tr("Import..."),{},id != 0 && !m_session.IsRunning()),
            MenuItem::Action(static_cast<int>(Action::ExportMenuGameRecipes),Tr("Export..."),{},id != 0 && !m_session.IsRunning()),
        }),
        MenuItem::Separator(),
        MenuItem::Action(static_cast<int>(Action::OpenMenuGameSaves), Tr("Open saves"), {}, id != 0),
        MenuItem::Action(static_cast<int>(Action::OpenMenuGameDirectory), Tr("Open Containing Folder")),
        MenuItem::Action(static_cast<int>(Action::CopyMenuGamePath), Tr("Copy File Path")),
    };
    if (m_gameMenuPoint)
    {
        m_gameMenu->ShowAt(items, *m_gameMenuPoint);
    }
    else
    {
        m_gameMenu->Show(items, origin);
    }
}

std::vector<MenuItem> MainWindow::CheatMenuItems(bool menuBar)
{
    // The same list for the status bar button and the Emulation menu
    std::vector<MenuItem> cheats;
    if (m_session.IsValid() && m_session.IsRunning())
    {
        m_session.Modules().OperatingSystem().VisitCheats(
            [](uint32_t id, const char *, const char * name, bool enabled, void * context) {
                const int action = static_cast<int>(Action::CheatFirst) + static_cast<int>(id);
                static_cast<std::vector<MenuItem> *>(context)->push_back(MenuItem::Check(action, name, enabled));
            }, &cheats);
    }
    std::vector<MenuItem> items;
    if (cheats.empty())
    {
        items.push_back(MenuItem::Heading(Tr("No cheats for this game build")));
    }
    else
    {
        // One line switches them all: on unless every cheat already is
        const bool all = std::all_of(cheats.begin(), cheats.end(), [](const MenuItem & item) { return item.checked; });
        items.push_back(MenuItem::Check(static_cast<int>(Action::ToggleAllCheats), Tr("Enable / disable all"), all));
        items.push_back(MenuItem::Separator());
        items.insert(items.end(), std::make_move_iterator(cheats.begin()), std::make_move_iterator(cheats.end()));
    }
    items.push_back(MenuItem::Separator());
    items.push_back(MenuItem::Action(static_cast<int>(Action::ReloadCheats), Tr("Reload cheat files")));
    if (menuBar)
    {
        items.push_back(MenuItem::Check(static_cast<int>(Action::ToggleCheatsButton), Tr("Show in the status bar"), uiSettings.showCheatsButton));
    }
    return items;
}

void MainWindow::ShowSelectMenu(Rml::Element * origin)
{
    std::vector<MenuItem> items;
    Rml::Element * popup = m_document->GetElementById("popup-menu");
    const Rml::Element * parent = origin->GetParentNode();
    popup->SetClass("graphics-popup", origin->GetId() == "scaling-filter");
    popup->SetClass("status-popup", parent != nullptr && parent->GetId() == "status-bar");
    if (origin->GetId() == "games-sort")
    {
        const int current = GameSort();
        for (const int sort : kOfferedSorts)
        {
            items.push_back(MenuItem::Choice(static_cast<int>(Action::GameSortFirst) + sort, Tr(kGameSorts[sort]), sort == current));
        }
    }
    else if (origin->GetId() == "profile")
    {
        const int active = UserProfiles::Active(m_profiles.size());
        for (int profile = 0; profile < static_cast<int>(m_profiles.size()); profile++)
        {
            items.push_back(MenuItem::Choice(static_cast<int>(Action::ProfileFirst) + profile, m_profiles[profile].name, profile == active));
        }
        items.push_back(MenuItem::Separator());
        items.push_back(MenuItem::Action(static_cast<int>(Action::OpenProfiles), Tr("Manage profiles")));
    }
    else if (origin->GetId() == "details-folders")
    {
        items.push_back(MenuItem::Action(static_cast<int>(Action::OpenSelectedSaveDirectory), Tr("Saves")));
        items.push_back(MenuItem::Action(static_cast<int>(Action::OpenSelectedCacheDirectory), Tr("Shader cache")));
        items.push_back(MenuItem::Action(static_cast<int>(Action::OpenShaderProfilesDirectory), "NXShader"));
        items.push_back(MenuItem::Action(static_cast<int>(Action::OpenSelectedModDirectory), Tr("Mods")));
    }
    else if (origin->GetId() == "docked-mode")
    {
        const bool docked = IsDocked();
        items.push_back(MenuItem::Choice(static_cast<int>(Action::SetDockedMode), Tr("Docked"), docked));
        items.push_back(MenuItem::Choice(static_cast<int>(Action::SetHandheldMode), Tr("Handheld"), !docked));
        // The resolution scale, in the same menu: one line with the current value, the scales in its submenu.
        // It cannot change while a game is running.
        const int current = ResolutionScale();
        const bool running = m_session.IsRunning();
        std::vector<MenuItem> scales;
        for (int scale = 0; scale < kResolutionScaleCount; scale++)
        {
            scales.push_back(MenuItem::Choice(static_cast<int>(Action::ResolutionScaleFirst) + scale, kResolutionScales[scale].label, scale == current));
        }
        MenuItem resolution = MenuItem::Submenu(Tr("Resolution scale"), std::move(scales));
        resolution.tag = kResolutionScales[current].label;
        resolution.enabled = !running;
        resolution.hint = running ? Tr("The resolution scale cannot change while a game is running")
                                  : Tr("Resolution scale: higher values give a sharper picture but need more graphics power.");
        items.push_back(MenuItem::Separator());
        items.push_back(std::move(resolution));
    }
    else if (origin->GetId() == "scaling-filter")
    {
        const RunningGameSettings store;
        m_presentationState = CurrentPresentationState(m_session, store);
        const auto active = static_cast<ScalingFilter>(store.GetInt(NXVideoSetting::GameScalingFilter));
        const auto custom_filter = CustomScalingFilter(store);
        const auto displayed = custom_filter == ScalingFilter::FsrEasu ? ScalingFilter::Fsr : custom_filter;
        const auto choose = [](int id, std::string label, bool checked, std::string hint = {}) {
            auto item = MenuItem::Choice(id, std::move(label), checked);
            item.hint = std::move(hint);
            item.stays = true;
            return item;
        };
        for (const auto profile : {ScalingFilter::AutoPerformance, ScalingFilter::AutoQuality}) {
            const auto* description = FindScalingFilter(static_cast<int>(profile));
            items.push_back(choose(static_cast<int>(Action::ScalingFilterFirst) + static_cast<int>(profile),
                Tr(description->label), active == profile, Tr(description->hint)));
            if (active == profile) items.back().tag = PresentationFilterBadge(m_presentationState);
        }
        if (active == ScalingFilter::AutoPerformance) {
            items.push_back(MenuItem::Slider(Tr("Contrast (CAS)"), MenuItem::Range{kCasSharpnessRange, 100,
                store.GetInt(NXVideoSetting::CASSharpness), true,
                Tr("Makes details stand out. Set to 0% to turn it off.")}));
        } else if (active == ScalingFilter::AutoQuality) {
            items.push_back(MenuItem::Slider(Tr("Contrast (RCAS)"), MenuItem::Range{kFilterSharpnessRange, kSharpnessMax,
                FsrSharpness::ToDisplay(store.GetInt(NXVideoSetting::GameFSPSharpness)), true,
                Tr("Makes the picture sharper when using FSR. Set to 0% to turn it off.")}));
        }
        std::vector<MenuItem> upscaling;
        for (const auto& filter : kScalingFilters) {
            if (!IsManualScalingFilter(filter.value)) continue;
            auto item = choose(static_cast<int>(Action::ScalingFilterFirst) + static_cast<int>(filter.value),
                Tr(filter.label), displayed == filter.value, Tr(filter.hint));
            if (filter.value == ScalingFilter::Fsr) {
                item.range = MenuItem::Range{kFilterSharpnessRange, kSharpnessMax,
                    custom_filter == ScalingFilter::FsrEasu ? 0 : FsrSharpness::ToDisplay(store.GetInt(NXVideoSetting::GameFSPSharpness)),
                    !IsAutomaticScalingFilter(active) && displayed == ScalingFilter::Fsr, Tr("Contrast (RCAS)") + " · " +
                        Tr("Makes the picture sharper when using FSR. Set to 0% to turn it off.")};
            }
            upscaling.push_back(std::move(item));
        }
        if (custom_filter == ScalingFilter::Gaussian)
            upscaling.push_back(choose(static_cast<int>(Action::ScalingFilterFirst) + static_cast<int>(ScalingFilter::Gaussian), Tr("Gaussian"), true));
        std::vector<MenuItem> downscaling{
            choose(static_cast<int>(Action::DownscaleBilinear), Tr("Bilinear"), store.GetInt(NXVideoSetting::DownscalingFilter) == 0,
                Tr("Makes a large picture smaller with very little graphics work.")),
            choose(static_cast<int>(Action::DownscaleArea), Tr("Area"), store.GetInt(NXVideoSetting::DownscalingFilter) == 1,
                Tr("Smooths jagged edges when making a large picture smaller.")),
        };
        const int aa = store.GetInt(NXVideoSetting::GameAntiAliasing);
        std::vector<MenuItem> antialiasing;
        std::string selected_aa;
        const auto add_aa = [&](AntiAliasing value, std::string label) {
            const bool selected = aa == static_cast<int>(value);
            if (selected) selected_aa = label;
            antialiasing.push_back(choose(static_cast<int>(Action::AntiAliasingFirst) + static_cast<int>(value),
                std::move(label), selected));
        };
        add_aa(AntiAliasing::None, Tr("None"));
        add_aa(AntiAliasing::Fxaa, "FXAA");
#ifdef NXEMU_ENABLE_INTEL_CMAA2
        const int api = store.GetInt(NXVideoSetting::GraphicsAPI);
        if (api == static_cast<int>(RendererBackend::Vulkan) ||
            api == static_cast<int>(RendererBackend::Metal))
            add_aa(AntiAliasing::Cmaa2Intel, "CMAA2");
#endif
        add_aa(AntiAliasing::SmaaHigh, "SMAA High");
        add_aa(AntiAliasing::Smaa, "SMAA Ultra");
        std::vector<MenuItem> controls{
            MenuItem::Submenu(Tr("Upscaling filter"), std::move(upscaling)),
            MenuItem::Submenu(Tr("Downscaling filter"), std::move(downscaling)),
            MenuItem::Submenu(Tr("Anti-aliasing"), std::move(antialiasing)),
        };
        controls[0].tag = "↑ " + ShortScalingFilterLabel(displayed);
        controls[1].tag = "↓ " + ShortScalingFilterLabel(
            store.GetInt(NXVideoSetting::DownscalingFilter) == 1 ? ScalingFilter::Area : ScalingFilter::Bilinear);
        controls[2].tag = std::move(selected_aa);
        const bool cas = !IsAutomaticScalingFilter(active) &&
            (displayed == ScalingFilter::NearestNeighbor || displayed == ScalingFilter::Bilinear ||
             displayed == ScalingFilter::CatmullRom || displayed == ScalingFilter::CatmullRomFast);
        controls.push_back(MenuItem::Slider(Tr("Contrast (CAS)"), MenuItem::Range{kCasSharpnessRange, 100,
            cas ? store.GetInt(NXVideoSetting::CASSharpness) : 0, cas,
            Tr("Makes details stand out with supported filters. Set to 0% to turn it off.")}));
        auto custom = MenuItem::Submenu(Tr("Custom"), std::move(controls));
        custom.id = static_cast<int>(Action::SelectCustomPresentation);
        custom.stays = true;
        custom.checked = !IsAutomaticScalingFilter(active);
        if (custom.checked) custom.tag = PresentationFilterBadge(m_presentationState);
        items.push_back(MenuItem::Separator());
        items.push_back(std::move(custom));
    }
    else if (origin->GetId() == "cheats-menu")
    {
        items = CheatMenuItems(false);
    }
    else if (origin->GetId() == "speed-settings")
    {
        const RunningGameSettings store;
        const int32_t accuracy = store.GetInt(NXCoreSetting::GameGpuAccuracy);
        const auto choose = [](Action id, std::string label, bool checked, std::string hint) {
            auto item = MenuItem::Choice(static_cast<int>(id), std::move(label), checked);
            item.hint = std::move(hint);
            item.stays = true;
            return item;
        };
        const auto check = [&store](const SpeedSetting & speed) {
            auto item = MenuItem::Check(static_cast<int>(speed.action), Tr(speed.label), store.GetBool(speed.game));
            item.hint = Tr(speed.hint);
            return item;
        };
        items.push_back(MenuItem::Heading(Tr("Accuracy")));
        for (const auto & choice : kAccuracyChoices)
        {
            if (AccuracyChoiceOffered(choice.value))
            {
                items.push_back(choose(choice.action, Tr(choice.label), accuracy == choice.value, Tr(choice.hint)));
            }
        }
        items.push_back(MenuItem::Separator());
        items.push_back(MenuItem::Heading(Tr("Speed hacks")));
        const auto api = static_cast<RendererBackend>(SettingsStore::GetInstance().GetInt(NXVideoSetting::GraphicsAPI));
        const bool reactive = store.GetBool(NXVideoSetting::GameEnableReactiveFlushing);
        const bool background = store.GetBool(NXVideoSetting::GameBackgroundGpuReadbacks);
        const bool backgroundSupported = BackgroundGpuReadbacksSupported(api, reactive);
        const bool skipSupported = SkipReadbackWaitSupported(api, reactive, background, IsGpuReadbackExact(true));
        for (const SpeedSetting & speed : kSpeedSettings)
        {
            auto item = check(speed);
            if (speed.action == Action::ToggleBackgroundReadbacks)
            {
                item.enabled = backgroundSupported;
                item.checked = item.checked && backgroundSupported;
            }
            else if (speed.action == Action::ToggleSkipReadbackWait)
            {
                item.indented = true;
                item.enabled = skipSupported;
                item.checked = item.checked && skipSupported;
            }
            items.push_back(std::move(item));
        }
    }
    if (items.empty())
    {
        m_gameMenu->Close();
    }
    else if (m_gameMenu->IsOpen() && m_gameMenu->Origin() == origin)
    {
        m_gameMenu->Update(items);
    }
    else
    {
        m_gameMenu->Show(items, origin);
    }
}

int MainWindow::EffectiveIconSize() const
{
    if (!uiSettings.fitCardsToWidth || uiSettings.gameListView)
    {
        return m_iconSize;
    }
    Rml::Element * grid = m_document != nullptr ? m_document->GetElementById("games-grid") : nullptr;
    if (grid == nullptr || grid->GetOffsetWidth() <= 0.0f)
    {
        return m_iconSize;
    }
    // The room of the scrollbar is always left out: measured with or without it, the size would flip
    // between two values, the cards' height showing then hiding the scrollbar each frame
    const float ratio = m_document->GetContext()->GetDensityIndependentPixelRatio();
    const float avail = (grid->GetOffsetWidth() - GridPadding(grid)) / ratio - static_cast<float>(kScrollbarWidth);
    const int baseGap = GameIconStep(m_iconSize) == 1 ? kSmallCardGap : kCardGap;
    const int baseStep = m_iconSize + 2 * kCardBorder + baseGap;
    const int columns = std::max(1, static_cast<int>(std::floor(avail / static_cast<float>(baseStep))));
    const int perColumn = static_cast<int>(std::floor((avail - 1.0f) / static_cast<float>(columns)));
    int fitted = perColumn - 2 * kCardBorder - kCardGap;
    if (GameIconStep(fitted) == 1)
    {
        // The smallest cards have a smaller gap; with it the size must stay among them, or the style
        // gives it the wider gap, the card no longer fits its column and a column drops, then comes back
        const int smallestMax = (kGameIconSteps[0] + kGameIconSteps[1]) / 2 - 1;
        fitted = std::min(perColumn - 2 * kCardBorder - kSmallCardGap, smallestMax);
    }
    return std::clamp(fitted, kGameIconMin, kGameIconMax + 120);
}

void MainWindow::ApplyIconSize()
{
    Rml::Element * grid = m_document->GetElementById("games-grid");
    if (grid == nullptr)
    {
        return;
    }
    const int size = EffectiveIconSize();
    m_appliedIconSize = size;
    const int step = GameIconStep(size);
    for (int other = 1; other <= kGameIconStepCount; other++)
    {
        grid->SetClass("size-" + std::to_string(other), other == step);
    }
    for (int i = 0; i < grid->GetNumChildren(); i++)
    {
        SizeCard(grid->GetChild(i), size);
    }
}

void MainWindow::SizeCard(Rml::Element * card, int size)
{
    Rml::Element * art = card->IsClassSet("rom-card") ? card->GetFirstChild() : nullptr;
    if (art != nullptr)
    {
        card->SetProperty(Rml::PropertyId::Width, Rml::Property(static_cast<float>(size + 2 * kCardBorder), Rml::Unit::DP));
        art->SetProperty(Rml::PropertyId::Height, Rml::Property(static_cast<float>(size), Rml::Unit::DP));
    }
}

float MainWindow::CardStep() const
{
    const float ratio = m_document->GetContext()->GetDensityIndependentPixelRatio();
    const int size = EffectiveIconSize();
    return static_cast<float>(size + 2 * kCardBorder + (GameIconStep(size) == 1 ? kSmallCardGap : kCardGap)) * ratio;
}

const GameEntry * MainWindow::SelectedGame() const
{
    const auto game = std::find_if(m_games.begin(), m_games.end(), [this](const GameEntry & entry) { return entry.path == m_selectedPath; });
    return game != m_games.end() ? &*game : nullptr;
}

void MainWindow::RequestSelectedDetails()
{
    if (SelectedGame() != nullptr && m_details.path != m_selectedPath && !m_session.IsRunning() && uiSettings.showGameDetails)
    {
        m_library.RequestDetails(m_session.Modules(), m_selectedPath);
    }
}

void MainWindow::RenderDetails()
{
    m_detailsDirty = false;
    const GameEntry * game = SelectedGame();
    if (game == nullptr)
    {
        m_detailsPanel->Clear();
        return;
    }
    const PlayTime::Record played = m_playTime.Of(game->programId);
    const std::string lastPlayed = PlayTime::Date(played.lastPlayed);
    GameHeader header;
    header.publisher = game->publisher;
    header.badges = {
        {game->version.empty() ? std::string() : "v" + game->version, Tr("Version")},
        {FileFormat(game->path), Tr("Format")},
        {FileSize(game->size), Tr("Size")},
        {PlayTime::Duration(played.seconds), Tr("Play time") + (lastPlayed.empty() ? std::string() : " · " + Tr("Last played") + " " + lastPlayed)},
    };
    header.titleId = game->programId != 0 ? std::string(stdstr_f("%016llX", static_cast<unsigned long long>(game->programId))) : std::string();
    m_detailsPanel->ShowGame(game->title, game->icon, header);
    if (m_details.path == m_selectedPath && m_details.programId != 0)
    {
        MarkOtherVersionMods(*game);
    }
    m_detailsPanel->ShowDetails(m_details.path == m_selectedPath && m_details.programId != 0 ? &m_details : nullptr, m_session.IsRunning(),
                                m_settingsContext.CanConfigure(m_details.programId), BuildNxdbView(*game));
}

namespace
{
std::string Megabytes(uint64_t size)
{
    return size >= 1024 * 1024 ? Tr("%1 MB", {stdstr_f("%.1f", static_cast<double>(size) / (1024.0 * 1024.0))})
                               : Tr("%1 KB", {stdstr_f("%llu", static_cast<unsigned long long>((size + 1023) / 1024))});
}

const char * KindName(Nxdb::Kind kind)
{
    switch (kind)
    {
    case Nxdb::Kind::Patch: return "patch";
    case Nxdb::Kind::Cheat: return "cheat";
    case Nxdb::Kind::Translation: return "translation";
    default: return "mod";
    }
}

// The game versions an entry names: the author's list, then the versions of its patches
std::vector<std::string> NamedVersions(const std::vector<std::string> & stated, const std::vector<Nxdb::Build> & builds)
{
    std::vector<std::string> versions = stated;
    for (const Nxdb::Build & build : builds)
    {
        if (!build.version.empty() && std::find(versions.begin(), versions.end(), build.version) == versions.end())
        {
            versions.push_back(build.version);
        }
    }
    std::sort(versions.begin(), versions.end());
    return versions;
}

std::vector<std::string> SplitList(const std::string & text)
{
    std::vector<std::string> items;
    for (size_t start = 0; start <= text.size();)
    {
        const size_t comma = std::min(text.find(',', start), text.size());
        if (comma > start)
        {
            items.push_back(text.substr(start, comma - start));
        }
        start = comma + 1;
    }
    return items;
}

std::string Joined(const std::vector<std::string> & parts, const char * separator)
{
    std::string text;
    for (const std::string & part : parts)
    {
        text += (text.empty() ? "" : separator) + part;
    }
    return text;
}

// Size, then who made it and under which license: "permission" when the author agreed to NXDB, "none" when they
// state no license (NXDB only links to their file)
std::string Facts(uint64_t size, const std::string & author, const std::string & license)
{
    std::string facts = Megabytes(size);
    if (!author.empty())
    {
        facts += " · " + Tr("by %1", {author});
    }
    facts += " · " + (license == "permission" ? Tr("with the author's permission")
                      : license == "none" || license.empty() ? Tr("no license stated by the author")
                                                             : Tr("license %1", {license}));
    return facts;
}
}

NxdbView MainWindow::BuildNxdbView(const GameEntry & game)
{
    NxdbView view;
    m_nxdbRows.clear();
    view.status = m_nxdb.Status();
    const auto database = m_nxdb.Database();
    const Nxdb::Game * entry = database && game.programId != 0 ? database->Find(game.programId) : nullptr;
    if (entry == nullptr)
    {
        return view;
    }
    if (const Nxdb::ShaderPack * pack = Nxdb::Client::PickShaderPack(*entry, game.version); pack != nullptr)
    {
        const bool exact = std::find(pack->versions.begin(), pack->versions.end(), game.version) != pack->versions.end();
        const std::filesystem::path file = Common::FS::GetYuzuPath(Common::FS::YuzuPath::YuzuDir) / "nxshader" / Nxdb::Client::ShaderPackFileName(game.programId, *pack);
        std::error_code ec;
        if (std::filesystem::exists(file, ec))
        {
            view.shaderPack = exact ? Tr("Shader pack downloaded for this version") : Tr("Shader pack of a nearby version downloaded") + " (" + Joined(pack->versions, ", ") + ")";
        }
    }
    const std::string language = m_interfaceLanguage.substr(0, 2);
    auto add = [&](NxdbRow row, const std::string & name, bool external, uint64_t title, const Nxdb::Sha256 & sha, const std::vector<std::string> & versions) {
        row.versions = Joined(versions, ", ");
        row.compatible = std::find(versions.begin(), versions.end(), game.version) != versions.end();
        NxdbService::Progress progress;
        if (m_nxdb.Installing(title, name, progress))
        {
            row.action = NxdbRow::Action::Installing;
            row.percent = progress.total != 0 ? static_cast<int>(progress.done * 100 / progress.total) : -1;
        }
        else
        {
            switch (m_nxdb.StateOf(title, name, sha))
            {
            case Nxdb::InstallState::Installed: row.action = NxdbRow::Action::Installed; break;
            case Nxdb::InstallState::UpdateAvailable: row.action = NxdbRow::Action::Update; break;
            case Nxdb::InstallState::Foreign: row.action = NxdbRow::Action::Blocked; break;
            default: row.action = NxdbRow::Action::Install; break;
            }
        }
        row.error = m_nxdb.Error(title, name);
        view.rows.push_back(std::move(row));
        m_nxdbRows.emplace_back(name, external);
    };
    // Translations into the interface language first
    std::vector<const Nxdb::External *> externals;
    for (const Nxdb::External & ex : entry->external)
    {
        externals.push_back(&ex);
    }
    std::stable_sort(externals.begin(), externals.end(), [&](const Nxdb::External * a, const Nxdb::External * b) {
        const auto speaks = [&](const Nxdb::External * e) { return std::find(e->languages.begin(), e->languages.end(), language) != e->languages.end(); };
        return speaks(a) && !speaks(b);
    });
    for (const Nxdb::External * ex : externals)
    {
        NxdbRow row;
        row.name = ex->name;
        row.category = KindName(ex->kind);
        row.description = ex->description;
        row.languages = Joined(ex->languages, " ");
        row.highlight = ex->kind == Nxdb::Kind::Translation && std::find(ex->languages.begin(), ex->languages.end(), language) != ex->languages.end();
        uint64_t size = ex->url.empty() ? 0 : ex->size;
        for (const Nxdb::ExternalFile & file : ex->files)
        {
            size += file.size;
        }
        row.facts = Facts(size, ex->author, ex->license);
        row.homepage = ex->homepage;
        add(std::move(row), ex->name, true, entry->title, Nxdb::Client::ExternalId(*ex), NamedVersions(ex->versions, ex->builds));
    }
    for (const Nxdb::Mod & mod : entry->mods)
    {
        if (mod.fix)
        {
            continue; // installed by itself for the library's games (NxdbService), listed with the add-ons
        }
        NxdbRow row;
        row.name = mod.name;
        row.category = KindName(mod.kind);
        row.description = mod.description;
        row.facts = Facts(mod.payloadSize, mod.author, mod.license);
        add(std::move(row), mod.name, false, entry->title, mod.payload, NamedVersions({}, mod.builds));
    }
    return view;
}

ModsDialog::Snapshot MainWindow::BuildModsSnapshot(uint64_t filterProgramId) const
{
    ModsDialog::Snapshot snap;
    snap.status = m_nxdb.Status();
    snap.revision = m_nxdb.Revision();
    snap.checking = m_nxdb.Checking();
    snap.locked = m_session.IsRunning();

    const auto database = m_nxdb.Database();
    const std::string language = m_interfaceLanguage.substr(0, 2);
    auto lower = [](const std::string & s) {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };
    auto compatFor = [](const std::vector<std::string> & versions, const std::string & gameVersion) {
        if (versions.empty() || gameVersion.empty())
        {
            return ModsDialog::Compat::Unknown;
        }
        return std::find(versions.begin(), versions.end(), gameVersion) != versions.end() ? ModsDialog::Compat::Match : ModsDialog::Compat::Mismatch;
    };

    std::vector<uint64_t> seenTitles;
    for (const GameEntry & game : m_games)
    {
        if (game.programId == 0)
        {
            continue;
        }
        if (std::find(seenTitles.begin(), seenTitles.end(), game.programId) != seenTitles.end())
        {
            continue;
        }
        seenTitles.push_back(game.programId);

        const bool isSelected = (m_details.programId == game.programId && m_details.path == m_selectedPath);
        const Nxdb::Game * dbGame = database ? database->Find(game.programId) : nullptr;
        const bool hasLocalMods = isSelected && std::any_of(m_details.addOns.begin(), m_details.addOns.end(),
                                                            [](const GameAddOn & a) { return a.kind == GameAddOn::Kind::Mod; });
        const bool hasNxdbMods = dbGame != nullptr && (!dbGame->mods.empty() || !dbGame->external.empty());
        if (hasLocalMods || hasNxdbMods || game.programId == filterProgramId)
        {
            snap.games.emplace_back(game.programId, game.title);
        }
        if (filterProgramId != 0 && game.programId != filterProgramId)
        {
            continue;
        }
        std::string gameVersion = game.version;
        if (isSelected)
        {
            bool hasUpdates = false;
            bool anyEnabled = false;
            for (const GameAddOn & addOn : m_details.addOns)
            {
                if (addOn.kind == GameAddOn::Kind::Update)
                {
                    hasUpdates = true;
                    if (addOn.enabled)
                    {
                        gameVersion = addOn.version;
                        anyEnabled = true;
                    }
                }
            }
            if (hasUpdates && !anyEnabled)
            {
                gameVersion.clear();
            }
        }

        const size_t gameStart = snap.entries.size();
        if (dbGame != nullptr)
        {
            auto addNxdb = [&](ModsDialog::Entry item, const std::string & name, bool external, const Nxdb::Sha256 & sha, const std::vector<std::string> & versions) {
                item.programId = game.programId;
                item.gameTitle = game.title;
                item.gameVersion = gameVersion;
                item.gameIcon = game.icon;
                item.name = name;
                item.versions = Joined(versions, ", ");
                item.compat = compatFor(versions, gameVersion);
                item.inNxdb = true;
                item.external = external;
                NxdbService::Progress progress;
                if (m_nxdb.Installing(game.programId, name, progress))
                {
                    item.action = NxdbRow::Action::Installing;
                    item.percent = progress.total != 0 ? static_cast<int>(progress.done * 100 / progress.total) : -1;
                }
                else
                {
                    switch (m_nxdb.StateOf(game.programId, name, sha))
                    {
                    case Nxdb::InstallState::Installed:
                        item.action = NxdbRow::Action::Installed;
                        item.managedByNxdb = true;
                        break;
                    case Nxdb::InstallState::UpdateAvailable:
                        item.action = NxdbRow::Action::Update;
                        item.managedByNxdb = true;
                        break;
                    case Nxdb::InstallState::Foreign:
                        item.action = NxdbRow::Action::Blocked;
                        break;
                    default:
                        item.action = NxdbRow::Action::Install;
                        break;
                    }
                }
                item.error = m_nxdb.Error(game.programId, name);
                snap.entries.push_back(std::move(item));
            };

            std::vector<const Nxdb::External *> externals;
            for (const Nxdb::External & ex : dbGame->external)
            {
                externals.push_back(&ex);
            }
            std::stable_sort(externals.begin(), externals.end(), [&](const Nxdb::External * a, const Nxdb::External * b) {
                const auto speaks = [&](const Nxdb::External * e) { return std::find(e->languages.begin(), e->languages.end(), language) != e->languages.end(); };
                return speaks(a) && !speaks(b);
            });
            for (const Nxdb::External * ex : externals)
            {
                ModsDialog::Entry item;
                item.category = KindName(ex->kind);
                item.tags = Joined(ex->tags, ",");
                item.description = ex->description;
                item.languages = ex->languages;
                item.highlight = ex->kind == Nxdb::Kind::Translation && std::find(ex->languages.begin(), ex->languages.end(), language) != ex->languages.end();
                uint64_t size = ex->url.empty() ? 0 : ex->size;
                for (const Nxdb::ExternalFile & file : ex->files)
                {
                    size += file.size;
                }
                item.sizeText = Megabytes(size);
                item.author = ex->author;
                item.license = ex->license == "permission" ? Tr("Author's permission")
                               : ex->license == "none" || ex->license.empty() ? std::string()
                                                                              : ex->license;
                item.homepage = ex->homepage;
                addNxdb(std::move(item), ex->name, true, Nxdb::Client::ExternalId(*ex), NamedVersions(ex->versions, ex->builds));
            }
            for (const Nxdb::Mod & mod : dbGame->mods)
            {
                ModsDialog::Entry item;
                item.category = KindName(mod.kind);
                item.fix = mod.fix;
                item.tags = Joined(mod.tags, ",");
                if (mod.kind == Nxdb::Kind::Translation)
                {
                    item.languages = mod.languages;
                }
                item.description = mod.description;
                item.sizeText = Megabytes(mod.payloadSize);
                item.author = mod.author;
                item.license = mod.license == "permission" ? Tr("Author's permission")
                               : mod.license == "none" || mod.license.empty() ? std::string()
                                                                              : mod.license;
                addNxdb(std::move(item), mod.name, false, mod.payload, NamedVersions({}, mod.builds));
            }
        }

        // Merge local add-ons for the currently selected game so installed mods show their toggle & live params
        if (isSelected)
        {
            for (size_t i = 0; i < m_details.addOns.size(); i++)
            {
                const GameAddOn & addOn = m_details.addOns[i];
                if (addOn.kind != GameAddOn::Kind::Mod)
                {
                    continue;
                }
                const std::string lowName = lower(addOn.name);
                bool merged = false;
                for (size_t j = gameStart; j < snap.entries.size(); j++)
                {
                    if (lower(snap.entries[j].name) == lowName)
                    {
                        snap.entries[j].installedLocally = true;
                        snap.entries[j].enabled = addOn.enabled;
                        snap.entries[j].addOnIndex = i;
                        snap.entries[j].params = addOn.params;
                        if (addOn.fix)
                        {
                            snap.entries[j].fix = true;
                        }
                        if (!addOn.versionWarning.empty())
                        {
                            snap.entries[j].compat = ModsDialog::Compat::Mismatch;
                        }
                        merged = true;
                        break;
                    }
                }
                if (!merged)
                {
                    ModsDialog::Entry item;
                    item.programId = game.programId;
                    item.gameTitle = game.title;
                    item.gameVersion = gameVersion;
                    item.gameIcon = game.icon;
                    item.name = addOn.name;
                    item.category = addOn.category.empty() ? "mod" : addOn.category;
                    item.fix = addOn.fix;
                    item.tags = addOn.tags;
                    if (!addOn.languages.empty())
                    {
                        item.languages = SplitList(addOn.languages);
                    }
                    item.versions = Joined(addOn.versions, ", ");
                    item.compat = !addOn.versionWarning.empty() ? ModsDialog::Compat::Mismatch : compatFor(addOn.versions, gameVersion);
                    item.installedLocally = true;
                    item.enabled = addOn.enabled;
                    item.addOnIndex = i;
                    item.params = addOn.params;
                    snap.entries.push_back(std::move(item));
                }
            }
        }
    }

    // Order: enabled/installed first, then highlighted translations, then alphabetical by game + name
    std::stable_sort(snap.entries.begin(), snap.entries.end(), [&](const ModsDialog::Entry & a, const ModsDialog::Entry & b) {
        const auto rank = [](const ModsDialog::Entry & e) {
            if (e.enabled) return 0;
            if (e.installedLocally || e.action == NxdbRow::Action::Installed || e.action == NxdbRow::Action::Update) return 1;
            if (e.highlight) return 2;
            return 3;
        };
        const int ra = rank(a), rb = rank(b);
        if (ra != rb) return ra < rb;
        if (filterProgramId == 0 && a.gameTitle != b.gameTitle) return a.gameTitle < b.gameTitle;
        return a.name < b.name;
    });

    return snap;
}

void MainWindow::MarkOtherVersionMods(const GameEntry & game)
{
    // The version that runs: the update that is on; none on with updates installed is the base game, whose version
    // the list does not know
    std::string running = game.version;
    bool hasUpdates = false;
    for (const GameAddOn & addOn : m_details.addOns)
    {
        if (addOn.kind == GameAddOn::Kind::Update)
        {
            hasUpdates = true;
            if (addOn.enabled)
            {
                running = addOn.version;
            }
        }
    }
    if (hasUpdates && std::none_of(m_details.addOns.begin(), m_details.addOns.end(),
                                   [](const GameAddOn & a) { return a.kind == GameAddOn::Kind::Update && a.enabled; }))
    {
        running.clear();
    }
    const auto database = m_nxdb.Database();
    const Nxdb::Game * entry = database ? database->Find(game.programId) : nullptr;
    for (GameAddOn & addOn : m_details.addOns)
    {
        addOn.versionWarning.clear();
        if (addOn.kind != GameAddOn::Kind::Mod || running.empty())
        {
            continue;
        }
        std::vector<std::string> versions = addOn.versions;
        if (versions.empty() && entry != nullptr)
        {
            // Installed from NXDB under its name: the versions NXDB states
            for (const Nxdb::External & ex : entry->external)
            {
                if (ex.name == addOn.name)
                {
                    versions = NamedVersions(ex.versions, ex.builds);
                }
            }
            for (const Nxdb::Mod & mod : entry->mods)
            {
                if (mod.name == addOn.name)
                {
                    versions = NamedVersions({}, mod.builds);
                }
            }
        }
        if (!versions.empty() && std::find(versions.begin(), versions.end(), running) == versions.end())
        {
            addOn.versionWarning = Tr("Made for") + " " + Joined(versions, ", ");
        }
    }
}

void MainWindow::InstallFromNxdb(size_t index)
{
    if (index >= m_nxdbRows.size() || m_details.programId == 0 || m_session.IsRunning())
    {
        return;
    }
    m_nxdb.Install(m_details.programId, m_nxdbRows[index].first, m_nxdbRows[index].second);
}

void MainWindow::OpenGameFolder(Action action, uint64_t programId)
{
    std::string directory;
    switch (action)
    {
    case Action::OpenSelectedSaveDirectory:
    {
        const uint8_t * user = m_profiles.empty() ? nullptr : m_profiles[UserProfiles::Active(m_profiles.size())].info.uuid;
        directory = GameDetailsReader::SaveDirectory(programId, user);
        break;
    }
    case Action::OpenSelectedCacheDirectory:
        directory = GameDetailsReader::CacheDirectory(programId);
        break;
    case Action::OpenShaderProfilesDirectory:
        directory = Common::FS::PathToUTF8String(VideoCommon::ShaderProfile::ProfileDirectory(Common::FS::GetYuzuPath(Common::FS::YuzuPath::YuzuDir)));
        break;
    case Action::OpenSelectedModDirectory:
        directory = GameDetailsReader::ModDirectory(programId);
        break;
    default:
        return;
    }
    if (directory.empty())
    {
        return;
    }
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path{Common::FS::ToU8String(directory)}, error);
    if (!error)
    {
        OpenDirectory(directory);
    }
}

void MainWindow::ToggleAddOn(size_t index)
{
    if (m_details.path != m_selectedPath || index >= m_details.addOns.size() || m_session.IsRunning())
    {
        return;
    }
    const bool updateToggled = m_details.addOns[index].kind == GameAddOn::Kind::Update;
    const std::vector<std::string> disabled = GameDetailsReader::DisabledAfterToggle(m_details, index);
    for (GameAddOn & addOn : m_details.addOns)
    {
        addOn.enabled = std::find(disabled.begin(), disabled.end(), addOn.key) == disabled.end();
    }
    m_detailsDirty = true;
    m_addOnsChanged |= updateToggled;
    m_library.RequestDetails(m_session.Modules(), m_selectedPath, m_details.programId, disabled);
}

void MainWindow::SetAddOnParam(size_t index, const std::string & name, const std::string & value)
{
    if (m_details.path != m_selectedPath || index >= m_details.addOns.size())
    {
        return;
    }
    GameAddOn & addOn = m_details.addOns[index];
    const auto param = std::find_if(addOn.params.begin(), addOn.params.end(), [&](const GameAddOnParam & p) { return p.name == name; });
    if (param == addOn.params.end() || param->value == value || std::find(param->values.begin(), param->values.end(), value) == param->values.end() ||
        (m_session.IsRunning() && !param->live))
    {
        return;
    }
    param->value = value;
    m_detailsDirty = true;
    m_library.SetAddOnParam(m_session.Modules(), m_details.programId, addOn.key, name, value);
}

void MainWindow::SelectGame(Rml::Element * card)
{
    if (card == m_selectedGame && (card != nullptr || m_selectedPath.empty()))
    {
        return;
    }
    m_detailsDirty = true;
    if (m_selectedGame != nullptr)
    {
        m_selectedGame->SetClass("selected", false);
    }
    m_selectedGame = card;
    m_selectedPath.clear();
    m_selectedProgramId = 0;
    if (m_selectedGame != nullptr)
    {
        m_selectedGame->SetClass("selected", true);
        const size_t index = static_cast<size_t>(m_selectedGame->GetAttribute<int>("data-game", -1));
        if (index < m_games.size())
        {
            m_selectedPath = m_games[index].path;
            m_selectedProgramId = m_games[index].programId;
        }
    }
    RequestSelectedDetails();
}

bool MainWindow::ShowSettingsPage(SettingsPage page)
{
    if (m_settingsContext.IsGame() && page != SettingsPage::General && page != SettingsPage::Advanced && page != SettingsPage::Debug) return false;
    switch (page)
    {
    case SettingsPage::General:
        m_generalDialog->Show();
        return m_generalDialog->IsVisible();
    case SettingsPage::Profiles:
        if (m_session.IsValid())
        {
            m_profilesDialog->Show();
        }
        return m_profilesDialog->IsVisible();
    case SettingsPage::Directories:
        m_directoriesDialog->Show();
        return m_directoriesDialog->IsVisible();
    case SettingsPage::Advanced:
    case SettingsPage::Debug:
        m_advancedDialog->ShowPage(page);
        return m_advancedDialog->IsVisible();
    }
    return false;
}

void MainWindow::ShowPanel(Panel panel)
{
    static const struct
    {
        Panel panel;
        const char * id;
    } panels[] = {
        {Panel::RomBrowser, "rom-browser-panel"},
        {Panel::Loading, "loading-panel"},
        {Panel::ProgramTransition, "program-transition-panel"},
        {Panel::Pause, "pause-panel"},
    };
    if (panel != m_panel)
    {
        m_gameMenu->Close();
    }
    m_panel = panel;
    for (const auto & entry : panels)
    {
        if (Rml::Element * element = m_document->GetElementById(entry.id))
        {
            element->SetClass("active", entry.panel == panel);
        }
    }
    m_document->SetClass("video-visible", panel == Panel::Renderer || panel == Panel::Pause);
}

void MainWindow::SyncInterfaceLanguage()
{
    const std::string language = InterfaceLanguage::Code();
    if (language == m_interfaceLanguage)
    {
        return;
    }
    m_interfaceLanguage = language;
    InterfaceLanguage::Use(language, m_assetDir);

    Translation::RefreshDocument(*m_document);
    m_aboutDialog->RefreshTranslation();
    m_firmwareDialog->RefreshTranslation();
    m_controllerDialog->RefreshTranslation();
    m_advancedDialog->RefreshLanguage();
    m_directoriesDialog->RefreshTranslation();
    m_profilesDialog->RefreshTranslation();
    m_modsDialog->RefreshTranslation();
    m_modsDialog->Refresh();
    m_generalDialog->RefreshLanguage();

    m_menuBar->Close();
    m_gameMenu->Close();
    m_pendingGameMenu = nullptr;
    m_pendingSelectMenu = nullptr;
    RebuildMenu();
    ApplyLibraryOptions();
    RenderGames();
    RenderVisibleGames();
    RenderDetails();
    UpdateScanIndicator();
    SyncPhase();
    UpdateStatusWidgets();
    UpdateStatusText();
    if (m_phase == EmulatorSession::Phase::Loading)
    {
        UpdateLoadingScreen();
    }
}

void MainWindow::SyncPhase()
{
    // A shader import loads the game out of sight: the window stays idle until it is unloaded.
    const bool importing = m_shaderImportDialog->Busy();
    const EmulatorSession::Phase phase = importing ? EmulatorSession::Phase::Idle : m_session.CurrentPhase();
    const bool emulating = m_session.IsRunning() && (phase == EmulatorSession::Phase::Running || phase == EmulatorSession::Phase::Paused);
    const bool paused = emulating && phase == EmulatorSession::Phase::Paused;
    m_document->SetClass("emulating", emulating);
    m_document->SetClass("game-paused", paused);
    m_document->SetClass("game-controls-visible", uiSettings.showEmulationControls && !importing && (m_session.IsRunning() || !m_pendingGame.empty()));
    if (Rml::Element * cheats = m_document->GetElementById("cheats-menu"))
    {
        cheats->SetClass("absent", !uiSettings.showCheatsButton);
    }
    for (const char * id : {"title-pause", "title-restart"})
    {
        if (Rml::Element * button = m_document->GetElementById(id))
        {
            if (!emulating && !button->HasAttribute("disabled"))
            {
                button->SetAttribute("disabled", "");
            }
            else if (emulating && button->HasAttribute("disabled"))
            {
                button->RemoveAttribute("disabled");
            }
        }
    }
    if (Rml::Element * pause = m_document->GetElementById("title-pause"))
    {
        pause->SetClass("active", paused);
        const std::string label = paused ? Tr("Resume emulation (F2)") : Tr("Pause emulation (F2)");
        if (pause->GetAttribute<Rml::String>("title", "") != label)
        {
            pause->SetAttribute("title", label);
        }
    }
    if (phase != m_phase)
    {
        m_phase = phase;
        m_menuDirty = true;
        m_detailsDirty = true;
        m_lastMeasure = 0;
        m_lastStatusUpdate = 0;
        UpdateDiscord();
        if (phase == EmulatorSession::Phase::Idle)
        {
            const bool wasGameShown = m_gameShown;
            m_gameShown = false;
            m_playingProgram = 0;
            m_details = {};
            RequestSelectedDetails();
            m_gamesDirty = true;
            m_hideUi = false;
            m_window.SetFullscreen(false);
            SetTitle({});
            if (wasGameShown && m_launchOptions.exitOnStop)
            {
                m_quit = true;
            }
        }
        else if (phase == EmulatorSession::Phase::Running && m_applyStartOptions)
        {
            m_applyStartOptions = false;
            if (IRomInfoPtr info(m_session.Modules().Systemloader().LoadedRomInfo()); info)
            {
                info->ReadProgramId(m_playingProgram);
            }
            if (!m_gameShown)
            {
                m_hideUi = uiSettings.startGamesWithUiHidden;
                const bool startFullscreen = m_launchOptions.fullscreenOverride.value_or(uiSettings.startGamesInFullscreen);
                if (startFullscreen && !m_launchOptions.headless)
                {
                    m_window.SetFullscreen(true);
                }
            }
        }
    }

    switch (m_phase)
    {
    case EmulatorSession::Phase::Idle: ShowPanel(Panel::RomBrowser); break;
    case EmulatorSession::Phase::Loading:
        if (m_gameShown)
        {
            ShowPanel(Panel::ProgramTransition);
            break;
        }
        UpdateLoadingScreen();
        ShowPanel(Panel::Loading);
        break;
    case EmulatorSession::Phase::Paused: ShowPanel(Panel::Pause); break;
    case EmulatorSession::Phase::Running:
        m_gameShown = true;
        ShowPanel(Panel::Renderer);
        break;
    }
    if (m_launchReady && !m_pendingGame.empty())
    {
        ShowPanel(Panel::Loading);
    }
    SetUiHidden(m_phase != EmulatorSession::Phase::Idle && (m_hideUi || m_window.IsFullscreen()));
    m_performance->Show(uiSettings.showPerformance && m_gameShown && emulating);
}

void MainWindow::UpdateDiscord()
{
    m_discord.SetEnabled(uiSettings.enableDiscordPresence);
    m_discord.Update(m_phase != EmulatorSession::Phase::Idle, SettingsStore::GetInstance().GetString(NXCoreSetting::GameName));
}

void MainWindow::DiscordSettingChanged(const char * /*setting*/, void * userData)
{
    static_cast<MainWindow *>(userData)->UpdateDiscord();
}

void MainWindow::SetUiHidden(bool hidden)
{
    m_document->SetClass("ui-hidden", hidden);
}

void MainWindow::RefreshFirmwareVersion()
{
    char firmware[32]{};
    const uint32_t length = m_session.Modules().Systemloader().GetInstalledFirmwareDisplayVersion(firmware, sizeof(firmware));
    m_firmwareVersion.assign(firmware, length);
    UpdateStatusText();
}

void MainWindow::LoadFile()
{
    const std::string filter = FileFilter({{Tr("Switch games"), "*.nx;*.dxci;*.dnsp;*.nro"}, {Tr("All files"), "*.*"}});
    Path selected;
    if (FileSelect(m_window.NativeHandle(), Path(Path::CURRENT_DIRECTORY), filter.c_str(), true, selected))
    {
        OpenGame(static_cast<const char *>(selected));
    }
}

void MainWindow::AnnounceGame(const std::string & path)
{
    m_gameShown = false;
    if (Rml::Element * search = m_document->GetElementById("games-search"))
    {
        search->Blur();
    }
    const GameEntry * game = FindLibraryGame(m_games, path);
    std::string title = game != nullptr ? game->title : std::string();
    if (game != nullptr && !game->icon.empty())
    {
        m_loadingScreen->Announce(title, game->icon);
        return;
    }

    std::vector<uint8_t> icon;
    if (IRomInfoPtr cached(m_session.CachedGameInfo(path)); cached)
    {
        if (title.empty())
        {
            title = RomProperties::Title(*cached);
        }
        icon = RomProperties::Icon(*cached);
    }
    m_loadingScreen->Announce(title, {}, std::move(icon));
}

void MainWindow::UpdateLoadingScreen()
{
    if (!m_loadingScreen->HasGame() && m_session.IsValid())
    {
        IRomInfoPtr info(m_session.Modules().Systemloader().LoadedRomInfo());
        if (info)
        {
            m_loadingScreen->SetGame(*info);
        }
    }
    m_loadingScreen->Update();
}

// The shaders the player left to the background when the game started: shown in the status
// bar beside the speed until they are ready, then "ready" for a moment.
void MainWindow::UpdateShaderProgress()
{
    constexpr uint64_t kReadyShownMs = 2500;
    Rml::Element * item = m_document->GetElementById("status-shaders");
    if (item == nullptr)
    {
        return;
    }
    uint32_t done = 0, total = 0;
    if (m_session.IsValid() && m_session.IsRunning())
    {
        m_session.Modules().Video().BackgroundShaderProgress(done, total);
    }
    const bool finished = total != 0 && done >= total;
    const uint64_t now = SDL_GetTicks();
    if (!finished)
    {
        m_shaderProgressFinished = 0;
    }
    else if (m_shaderProgressFinished == 0)
    {
        m_shaderProgressFinished = now;
    }
    const bool show = total != 0 && (!finished || now - m_shaderProgressFinished < kReadyShownMs);
    m_document->SetClass("shaders-background", show);
    item->SetClass("finished", finished);
    std::string text = !show ? std::string() : finished ? Tr("Shaders ready") : Tr("Preparing shaders") + "  " + std::to_string(done) + " / " + std::to_string(total);
    if (text != m_shaderProgressText)
    {
        const bool wasShown = !m_shaderProgressText.empty();
        m_shaderProgressText = std::move(text);
        SetText("status-shaders-text", m_shaderProgressText);
        if (wasShown != show)
        {
            UpdateStatusText(); // The builds count hides while the background count shows.
        }
    }
    if (!show)
    {
        return;
    }
    if (Rml::Element * fill = m_document->GetElementById("status-shaders-fill"))
    {
        fill->SetProperty(Rml::PropertyId::Width, Rml::Property(100.0f * done / total, Rml::Unit::PERCENT));
    }
}

void MainWindow::LayoutGameArea()
{
    Rml::Element * contents = m_document->GetElementById("main-contents");
    if (contents == nullptr)
    {
        return;
    }
    const Rml::Vector2f offset = contents->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f size = contents->GetBox().GetSize(Rml::BoxArea::Border);
    const PixelRect area{
        static_cast<int>(std::lround(offset.x)),
        static_cast<int>(std::lround(offset.y)),
        static_cast<int>(std::lround(size.x)),
        static_cast<int>(std::lround(size.y)),
    };
    if (area.width <= 0 || area.height <= 0 || area == m_gameArea)
    {
        return;
    }
    m_gameArea = area;
    // RmlUi lays out this area in drawable pixels, which the video renderer also expects.
    m_session.SetViewportSize(static_cast<uint32_t>(area.width), static_cast<uint32_t>(area.height));
}

void MainWindow::SetTitle(const std::string & game)
{
    SetText("title-text", game);
    if (Rml::Element * title = m_document->GetElementById("title-text"))
    {
        title->SetAttribute("title", game);
    }
    if (game.empty())
    {
        m_document->SetClass("has-game-icon", false);
        if (Rml::Element * icon = m_document->GetElementById("title-game-icon"))
        {
            icon->RemoveAttribute("src");
        }
    }
    m_document->SetClass("has-game", !game.empty());
    ShowVersion();
    m_window.SetTitle("NXEmu " + std::string(VER_FILE_VERSION_STR) + (game.empty() ? std::string() : " - " + game));
}

void MainWindow::ShowVersion()
{
    const std::string version = VER_FILE_VERSION_STR;
    const size_t dash = version.find('-');
    const std::string shortVersion = version.substr(0, dash == std::string::npos ? dash : version.find('-', dash + 1));
    SetText("title-version", shortVersion);
    if (Rml::Element * badge = m_document->GetElementById("title-version"))
    {
        badge->SetAttribute("title", version);
        badge->SetClass("copied", m_versionCopiedUntil != 0);
    }
}

void MainWindow::RevealMouseCursor()
{
    m_mouseMovedAt = SDL_GetTicks();
    if (m_mouseHidden)
    {
        m_mouseHidden = false;
        SDL_ShowCursor();
    }
}

void MainWindow::UpdateMouseCursor()
{
    bool hide = false;
    if (m_phase == EmulatorSession::Phase::Running && GameArea() != nullptr && SDL_GetTicks() - m_mouseMovedAt >= kMouseHideMs && !DialogOpen() &&
        !m_menuBar->IsOpen() && !m_gameMenu->IsOpen())
    {
        float x = 0;
        float y = 0;
        SDL_GetMouseState(&x, &y);
        const float scale = m_window.PixelScale();
        const int px = static_cast<int>(x * scale);
        const int py = static_cast<int>(y * scale);
        const bool over = px >= m_gameArea.x && py >= m_gameArea.y && px < m_gameArea.x + m_gameArea.width && py < m_gameArea.y + m_gameArea.height;
        hide = over && (SDL_GetWindowFlags(m_window.Handle()) & SDL_WINDOW_MOUSE_FOCUS) != 0;
    }
    if (hide != m_mouseHidden)
    {
        m_mouseHidden = hide;
        if (hide)
        {
            SDL_HideCursor();
        }
        else
        {
            SDL_ShowCursor();
        }
    }
}

void MainWindow::SyncWindowState()
{
    const bool fullscreen = m_window.IsFullscreen();
    const Hidden hiddenBy = fullscreen ? Hidden::Fullscreen : m_hideUi ? Hidden::Interface : Hidden::Nothing;
    if (hiddenBy != m_hiddenBy)
    {
        m_hiddenBy = hiddenBy;
        m_hintDue = hiddenBy != Hidden::Nothing;
        m_hintUntil = 0;
    }
    if (m_hintDue && m_panel == Panel::Renderer)
    {
        m_hintDue = false;
        m_hintUntil = SDL_GetTicks() + kGameHintMs;
        SetText("game-hint-text", fullscreen ? Tr("Press %1 or %2 to leave fullscreen", {Hotkeys::Get(HotkeyId::ExitFullscreen).Label(), Hotkeys::Get(HotkeyId::Fullscreen).Label()})
                                             : Tr("Press %1 to show the interface", {Hotkeys::Get(HotkeyId::HideUi).Label()}));
    }
    if (m_hintUntil != 0 && SDL_GetTicks() >= m_hintUntil)
    {
        m_hintUntil = 0;
    }
    if (Rml::Element * hint = m_document->GetElementById("game-hint"))
    {
        hint->SetClass("shown", m_hintUntil != 0);
    }
    if (m_versionCopiedUntil != 0 && SDL_GetTicks() >= m_versionCopiedUntil)
    {
        m_versionCopiedUntil = 0;
        ShowVersion();
    }
    m_document->SetClass("fullscreen", fullscreen);
    m_document->SetClass("maximised", m_window.IsMaximised());
    if (m_window.HiddenFrame() != m_hiddenFrame)
    {
        m_hiddenFrame = m_window.HiddenFrame();
        m_document->SetProperty(Rml::PropertyId::PaddingTop, Rml::Property(static_cast<float>(m_hiddenFrame), Rml::Unit::PX));
        m_document->SetProperty(Rml::PropertyId::PaddingRight, Rml::Property(static_cast<float>(m_hiddenFrame), Rml::Unit::PX));
        m_document->SetProperty(Rml::PropertyId::PaddingBottom, Rml::Property(static_cast<float>(m_hiddenFrame), Rml::Unit::PX));
        m_document->SetProperty(Rml::PropertyId::PaddingLeft, Rml::Property(static_cast<float>(m_hiddenFrame), Rml::Unit::PX));
    }
}

const PixelRect * MainWindow::GameArea() const
{
    const bool playing = m_panel == Panel::Renderer || m_panel == Panel::Pause;
    return playing && m_gameArea.width > 0 ? &m_gameArea : nullptr;
}

bool MainWindow::AttachVideo()
{
    if (m_session.IsValid() && m_window.AttachVideo(m_session.Modules().Video()))
    {
        return true;
    }
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "NXEmu", m_window.Error().c_str(), m_window.Handle());
    m_quit = true;
    return false;
}

void MainWindow::ResetWindowSize(int width, int height)
{
    m_window.SetFullscreen(false);
    m_window.SetClientSize(width, height);
}

void MainWindow::MeasureGame()
{
    m_speedText.clear();
    const bool measured = m_longestMeasured;
    const bool gpuTimeMeasured = m_gpuTimeMeasured;
    m_longestMeasured = false;
    m_gpuTimeMeasured = false;
    bool machine = false;
    if (m_session.IsValid() && m_session.IsRunning())
    {
        IOperatingSystem & os = m_session.Modules().OperatingSystem();
        IVideo & video = m_session.Modules().Video();
        m_longestMeasured = m_performance->Shown();
        m_gpuTimeMeasured = m_longestMeasured && PerformanceOverlay::Has(PerformanceItem::GpuTime);
        machine = m_longestMeasured && PerformanceOverlay::WantsMachine();
        os.MeasureGameFrames(m_longestMeasured);
        video.MeasureGpuTime(m_gpuTimeMeasured);
        const PerfStatsResults stats = os.GetAndResetPerfStats();
        PerformanceOverlay::Details details;
        details.frames = m_frameTimes.data();
        details.frameCount = m_longestMeasured ? os.GameFrameTimes(m_frameTimes.data(), static_cast<uint32_t>(m_frameTimes.size())) : 0;
        details.duplicateMemory = m_longestMeasured && PerformanceOverlay::Has(PerformanceItem::Memory) ? os.DuplicateResidentMemory() : 0;
        const uint64_t gpuTime = m_gpuTimeMeasured ? video.GpuTimeNs() : 0;
        if (gpuTimeMeasured && m_gpuTimeMeasured && details.frameCount != 0 && gpuTime > m_gpuTimeNs)
        {
            details.gpuTime = static_cast<double>(gpuTime - m_gpuTimeNs) / 1e6 / details.frameCount;
        }
        m_gpuTimeNs = gpuTime;
        if (machine)
        {
            if (!m_machine.Running())
            {
                m_machine.Start(m_window.Renderer().Graphics());
            }
            details.machine = m_machine.Usage();
        }
        if (measured && m_longestMeasured && !os.IsEmulationPaused())
        {
            m_performance->Add(stats, video.ShadersBuilding(), CurrentSpeedMode() != SpeedMode::Limited, CurrentSpeedMode() == SpeedMode::Uncapped, details);
        }
        if (std::isfinite(stats.average_game_fps) && stats.average_game_fps != 0)
        {
            m_speedText = stdstr_f("%.0f", std::round(stats.average_game_fps));
        }
    }
    if (!machine)
    {
        m_machine.Stop();
    }
    UpdateStatusText();
}

void MainWindow::UpdateStatusText()
{
    std::string cpu_backend;
    if (uiSettings.showCpuBackend && m_session.IsValid() && m_session.IsRunning())
    {
        if (IKernelProcess* process = m_session.Modules().OperatingSystem().CurrentProcess())
        {
            // Use the same eligibility as CreateCpuCore, after process creation. The
            // configured backend alone can still fall back for this particular game.
            const bool native = process->Is64Bit() && process->IsApplication() &&
                                SettingsStore::GetInstance().GetBool(NXCpuSetting::NceEnabled);
            // The graphics backend in place of AArch64/AArch32: the address space width
            // already tells 64 from 32-bit, and the renderer is what a test has to be sure of.
            const char * const renderer = m_session.Modules().Video().RendererName();
            cpu_backend = std::string(native ? "NCE" : "Dynarmic") + " · " +
                          (renderer != nullptr && *renderer != '\0' ? renderer : "?") + " · " +
                          std::to_string(process->GetPageTable().GetAddressSpaceWidth()) + "-bit";
        }
    }
    SetText("title-cpu-backend", cpu_backend);
    m_document->SetClass("show-cpu-backend", !cpu_backend.empty());

    // RML: the shaders being built, then the speed, its number as wide for 1 as
    // for 999 frames a second so that nothing beside it moves.
    std::string status;
    const auto encode = [](const std::string & text) { return Rml::StringUtilities::EncodeRml(text); };
    if (m_session.IsValid() && m_session.IsRunning())
    {
        if (m_session.Modules().OperatingSystem().IsEmulationPaused())
        {
            status += "<span class=\"status-paused\">" + encode(Tr("Paused")) + "</span>";
        }
        // The background shaders show their own count, which includes these builds.
        const uint32_t shaders = m_shaderProgressText.empty() ? m_session.Modules().Video().ShadersBuilding() : 0;
        if (shaders > 0)
        {
            status += "<span class=\"status-building\"><img class=\"status-loader\" src=\"images/loader.png\" />" + encode(TrCount("Building: %n shader", "Building: %n shaders", shaders)) + "</span>";
        }
        if (!m_speedText.empty())
        {
            status += "<span class=\"status-metric-value status-fps-number\">" + encode(m_speedText) +
                      "</span><span class=\"status-metric-label\">FPS</span>";
        }
    }
    else if (!m_firmwareVersion.empty())
    {
        status = "<span class=\"status-metric-label status-firmware-label\">" + encode(Tr("Firmware")) +
                 "</span><span class=\"status-metric-value\">" + encode(m_firmwareVersion) + "</span>";
    }
    if (Rml::Element * text = m_document->GetElementById("status-text"); text != nullptr && text->GetInnerRML() != status)
    {
        text->SetInnerRML(status);
    }
    const SpeedMode speedMode = CurrentSpeedMode();
    const bool unlocked = m_session.IsRunning() && !m_speedText.empty() && speedMode != SpeedMode::Limited;
    m_document->SetClass("speed-unlocked", unlocked);
    m_document->SetClass("speed-uncapped", unlocked && speedMode == SpeedMode::Uncapped);
    if (Rml::Element * sign = m_document->GetElementById("status-unlocked"))
    {
        sign->SetAttribute("title", speedMode == SpeedMode::Uncapped ? Tr("Unlocked, no VSync") : Tr("Unlocked, shown at the VSync setting"));
    }
}

void MainWindow::SetText(const char * id, const std::string & text)
{
    Rml::Element * element = m_document->GetElementById(id);
    if (element == nullptr)
    {
        return;
    }
    const Rml::String rml = Rml::StringUtilities::EncodeRml(text);
    if (element->GetInnerRML() != rml)
    {
        element->SetInnerRML(rml);
    }
}

void MainWindow::StopGame()
{
    if (!m_pendingGame.empty())
    {
        m_pendingGame.clear();
        m_launchReady = false;
        m_firmwareOfferedFor.clear();
        m_menuDirty = true;
    }
    if (m_session.IsLaunching())
    {
        m_session.Stop();
    }
    else if (m_session.IsRunning() && (m_session.ImportingShaders() || ConfirmStop(Tr("NXEmu - Stop Emulation"))))
    {
        m_session.Stop();
    }
}

bool MainWindow::ConfirmStop(const std::string & title)
{
    if (m_launchOptions.noConfirmStop || !uiSettings.confirmBeforeStopping)
    {
        return true;
    }
    const std::string message = m_session.Modules().OperatingSystem().GetExitLocked()
                                    ? Tr("The currently running application has requested NXEmu to not exit.\n\nWould you like to bypass this and stop emulation anyway?")
                                    : Tr("Are you sure you want to stop the emulation?\n\nAny unsaved progress will be lost.");
    return g_notify->Query(message.c_str(), title.c_str()) == NotificationResponse::Yes;
}
