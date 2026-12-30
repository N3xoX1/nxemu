#pragma once
#include "about_dialog.h"
#include "advanced_dialog.h"
#include "controller_dialog.h"
#include "directories_dialog.h"
#include "firmware_dialog.h"
#include "shader_import_dialog.h"
#include "shader_profile_dialog.h"
#include "general_dialog.h"
#include "game_details_panel.h"
#include "hotkeys.h"
#include "loading_screen.h"
#include "menu_bar.h"
#include "popup_menu.h"
#include "profiles_dialog.h"
#include "settings_context.h"
#include <nxemu-core/settings/gpu_accuracy.h>
#include "performance_overlay.h"
#include "settings_page.h"
#include "tooltip.h"
#include "user_profiles.h"
#include "volume_control.h"
#include <SDL3/SDL.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <nxemu/ui/applets/applet_message.h>
#include <nxemu/ui/applets/mii_editor.h>
#include <nxemu-module-spec/system_loader.h>
#include <nxemu/ui/applets/software_keyboard.h>
#include <nxemu/ui/applets/system_browser.h>
#include <nxemu/ui/emulation/emulator_session.h>
#include <nxemu/ui/host/shell.h>
#include <nxemu/ui/host/ui_window.h>
#include <nxemu/ui/library/game_library.h>
#include <nxemu/ui/library/game_directory_watcher.h>
#include <nxemu/ui/host/discord_presence.h>
#include <nxemu/ui/library/input_recordings.h>
#include <nxemu/ui/library/play_time.h>
#include <nxemu/ui/library/save_states.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace Rml
{
class Element;
class ElementDocument;
} // namespace Rml

class MainWindow final : private EmulatorSession::Listener
{
public:
    struct LaunchOptions
    {
        std::optional<bool> fullscreenOverride;
        bool exitOnStop = false;
        bool exitOnError = false;
        bool noConfirmStop = false;
        bool headless = false;
        std::filesystem::path gpuCapture;
        bool stopAfterReplay = false;
    };

    MainWindow(UiWindow & window, EmulatorSession & session, GameLibrary & library, std::filesystem::path assetDir);
    ~MainWindow();

    void SetLaunchOptions(const LaunchOptions & options) { m_launchOptions = options; }
    bool Create();
    void OpenGame(const std::string & path, int32_t programIndex = 0, InputMovie movie = {});
    void RequestQuit();
    void RevealMouseCursor();
    bool QuitRequested() const { return m_quit; }
    bool HadSessionError() const { return m_hadSessionError; }

    void HandleEvent(const SDL_Event & event);
    void Update();
    bool Still() const;
    const PixelRect * GameArea() const;

private:
    MainWindow(const MainWindow &) = delete;
    MainWindow & operator=(const MainWindow &) = delete;

    enum class Action : int
    {
        LoadFile = 1,
        Exit,
        OpenAppDirectory,
        OpenLogDirectory,
        OpenCrashDirectory,
        PauseOrContinue,
        Stop,
        Restart,
        ReloadCheats,
        ToggleAllCheats,
        ToggleCheatsButton,
        ToggleEmulationControls,
        ToggleSpeedLimit,
        SpeedLimited,
        SpeedUnlocked,
        SpeedUncapped,
        ToggleStartGamesInFullscreen,
        ToggleStartGamesWithUiHidden,
        ToggleAirplaneMode,
        ToggleFullscreen,
        ExitFullscreen,
        ToggleHideUi,
        TogglePerformance,
        ToggleDockedMode,
        ResetWindowSize720p,
        ResetWindowSize900p,
        ResetWindowSize1080p,
        OpenSettings,
        ConfigureSelectedGame,
        OpenProfiles,
        OpenGameDirectories,
        OpenDiscord,
        OpenReportIssues,
        OpenAbout,
        InstallFirmware,
        ConfigureControllers,
        StartMenuGame,
        ExportMenuGameShaders,
        ImportMenuGameShaders,
        ExportMenuGameRecipes,
        ImportMenuGameRecipes,
        OpenMenuGameDirectory,
        CopyMenuGamePath,
        ConfigureMenuGame,
        OpenMenuGameSaves,
        ExportMenuGameSaves,
        ClearMenuGameCache,
        ResetVolumeOverrides,
        SetDockedMode,
        SetHandheldMode,
        ToggleGameDetails,
        ToggleCardInformation,
        ShowGridView,
        ShowListView,
        TogglePlayTime,
        ToggleCardTitle,
        ToggleFitToWidth,
        PlaySelectedGame,
        OpenSelectedSaveDirectory,
        OpenSelectedCacheDirectory,
        OpenShaderProfilesDirectory,
        OpenSelectedModDirectory,
        CopyVersion,
        FsrBenchmarkLegacy,
        FsrBenchmarkOptimized,
        DownscaleBilinear,
        DownscaleArea,
        SelectCustomPresentation,
        SpeedAccuracyUseSystem,
        SpeedAccuracyAutomatic,
        SpeedAccuracyExtreme,
        SpeedAccuracyCustom,
        SpeedAccuracyNormal,
        SpeedAccuracyHigh,
        ToggleBackgroundReadbacks,
        ToggleSkipReadbackWait,
        QuickSave,
        QuickLoad,
        OpenStatesDirectory,
        RecordInputs,
        RestartAndRecordInputs,
        ReplayInputsFile,
        OpenInputsDirectory,
        StopInputMovie,
        RecordMenuGameInputs,
        ReplayMenuGameInputsFile,
        OpenMenuGameInputsDirectory,
        SaveBackupFirst = 840,      // one per copy of the saves of the menu's game, to restore it
        AntiAliasingFirst = 860,    // one per AntiAliasing value
        ProfileFirst = 880,         // one per profile, to play as it
        ResolutionScaleFirst = 900, // one per ResolutionSetup value
        GameSortFirst = 920,        // one per way of sorting the games
        ScalingFilterFirst = 940,   // one per ScalingFilter value
        AddOnFirst = 960,           // one per add-on of the selected game, to switch it
        RecentFileFirst = 1000,
        RecentStateFirst = 2000,       // one per state of the running game, newest first
        RecordingFirst = 3000,         // one per recording of the inputs of the running game
        MenuGameRecordingFirst = 3100, // the same for the game of the context menu
        CheatFirst = 0x10000000,
    };

    enum class Panel
    {
        RomBrowser,
        Loading,
        ProgramTransition,
        Pause,
        Renderer,
    };

    VideoPresentationState m_presentationState{};

    // EmulatorSession::Listener
    void OnModulesReleasing() override;
    void OnModulesReady(bool gameStarting) override;
    void OnGameStarted(const std::string & path) override;
    void OnSessionError(const std::string & message) override;
    void OnInputMovieEnded(InputMovieMode mode, const std::string & error) override;
    void OnShaderImportFinished(const std::string & error) override;
    void OnStateWorkFinished(EmulatorSession::StateWork work, const std::string & error) override;

    void Post(Action action);
    void RunPendingWork();
    void Run(Action action);
    struct HotkeyAction
    {
        HotkeyId id;
        Action action;
    };
    static const HotkeyAction kHotkeyActions[];

    std::string ShortcutLabel(Action action) const;
    void BindEvents();
    void RebuildMenu();
    void AddGames(std::vector<FoundGame> found);
    void RescanGames();
    void WatchGameDirectories();
    void FinishRescan();
    void ReleaseIcons(const std::vector<GameEntry> & games);
    void UpdateScanIndicator();
    void RenderGames();
    void RenderVisibleGames();
    std::string IconRml(const std::string & icon);
    void LoadPendingIcons();
    void ReleaseUnusedIcons(size_t inUse);
    std::string CardRml(size_t index);
    std::string ListRowRml(size_t index, size_t number);
    void ApplyLibraryOptions();
    void LayoutList();
    void SaveIconSize();
    void FitWindowToCards();
    void ShowSelectMenu(Rml::Element * origin);
    std::vector<MenuItem> CheatMenuItems(bool menuBar);
    MenuItem StateMenu(bool playing);
    bool CanUseStates() const; // Not while one is saved or loaded
    void QuickSave();
    void LoadState(size_t index);
    void ShowGameMessage(const std::string & text, uint64_t forMs = 0);
    void ShowGameMenu(Rml::Element * origin);
    void SetMenuRange(int id, int value);
    void SetDockedMode(bool docked);
    void ToggleSpeedSetting(const char * key);

    // The speed settings that apply at once while a game runs, as the bolt menu shows them
    struct SpeedSetting
    {
        Action action;
        const char * system;
        const char * game;
        const char * label;
        const char * hint;
    };
    static const SpeedSetting kSpeedSettings[2];

    struct AccuracyChoice
    {
        Action action;
        int32_t value;
        const char * label;
        const char * hint;
    };
    static const AccuracyChoice kAccuracyChoices[6];
    void RefreshProfiles();
    void UpdateStatusWidgets();
    void UpdateSurroundBadge();
    int EffectiveIconSize() const;
    void ApplyIconSize();
    static void SizeCard(Rml::Element * card, int size);
    float CardStep() const;
    void SelectGame(Rml::Element * card);
    const GameEntry * SelectedGame() const;
    void RequestSelectedDetails();
    void RenderDetails();
    void ToggleAddOn(size_t index);
    void OpenGameFolder(Action action, uint64_t programId);
    std::string SaveDirectory(uint64_t programId) const;
    const uint8_t * ActiveUser() const;
    void RestoreSaves(size_t backup);
    void SyncPhase();
    void SyncInterfaceLanguage();
    void UpdateDiscord();
    static void DiscordSettingChanged(const char * setting, void * userData);
    void ShowPanel(Panel panel);
    void SetUiHidden(bool hidden);
    void LoadFile();
    void RefreshFirmwareVersion();
    bool DialogOpen() const;
    void AnnounceGame(const std::string & path);
    void UpdateLoadingScreen();
    void UpdateShaderProgress();
    void LayoutGameArea();
    void StopGame();
    bool ShowSettingsPage(SettingsPage page);
    void SetTitle(const std::string & game);
    void ShowVersion();
    void SyncWindowState();
    bool AttachVideo();
    void ResetWindowSize(int width, int height);
    void MeasureGame();
    void UpdateStatusText();
    void TriggerGpuCapture();
    void UpdateGpuCapture();
    void CaptureNotice(const std::string & text, uint64_t duration = 0);
    void UpdateMouseCursor();
    void SetText(const char * id, const std::string & text);

    void RestartGame(InputMovie movie = {});
    // Recorded inputs of the running game, or of the one of the context menu
    MenuItem ReplayMenu(bool menuGame, bool enabled);
    void RecordInputs();
    void PlayInputs(bool menuGame, InputMovieMode mode, const std::filesystem::path & file);
    void ReplayInputsFile(bool menuGame);
    bool ConfirmStop(const std::string & title);

    UiWindow & m_window;
    EmulatorSession & m_session;
    GameLibrary & m_library;
    const std::filesystem::path m_assetDir;
    std::string m_interfaceLanguage;
    Rml::ElementDocument * m_document = nullptr;
    std::unique_ptr<MenuBar> m_menuBar;
    std::unique_ptr<PopupMenu> m_gameMenu;
    std::unique_ptr<LoadingScreen> m_loadingScreen;
    std::unique_ptr<Tooltip> m_tooltip;
    std::unique_ptr<Tooltip> m_dialogTooltip;
    std::unique_ptr<PerformanceOverlay> m_performance;
    std::unique_ptr<SoftwareKeyboard> m_softwareKeyboard;
    std::unique_ptr<MiiEditor> m_miiEditor;
    std::unique_ptr<AppletMessage> m_appletMessage;
    // The system's browser opens a page's file without the arguments after its '?'.
    SystemBrowser m_systemBrowser{[](const std::string & target, bool file, const std::string &) { QueueOpen(target, file); }};
    std::unique_ptr<GameDetailsPanel> m_detailsPanel;
    GameDetails m_details;
    bool m_detailsDirty = false;
    bool m_detailsReload = false;
    bool m_addOnsChanged = false;
    bool m_longestMeasured = false;
    bool m_gpuTimeMeasured = false;
    uint64_t m_gpuTimeNs = 0;
    std::vector<float> m_frameTimes = std::vector<float>(1024);
    MachineMonitor m_machine;
    std::unique_ptr<VolumeControl> m_volume;
    std::vector<UserProfile> m_profiles;
    uint64_t m_lastStatusUpdate = 0;
    uint64_t m_gameMessageUntil = 0;
    std::vector<SaveStates::Entry> m_states; // of the running game, as the menu shows them
    SettingsContext m_settingsContext;
    std::unique_ptr<AboutDialog> m_aboutDialog;
    std::unique_ptr<FirmwareDialog> m_firmwareDialog;
    std::unique_ptr<ShaderImportDialog> m_shaderImportDialog;
    std::unique_ptr<ShaderProfileDialog> m_shaderProfileDialog;
    std::string m_firmwareVersion;
    std::string m_firmwareOfferedFor;
    std::unique_ptr<GeneralDialog> m_generalDialog;
    std::unique_ptr<AdvancedDialog> m_advancedDialog;
    std::unique_ptr<ControllerDialog> m_controllerDialog;
    std::unique_ptr<DirectoriesDialog> m_directoriesDialog;
    std::unique_ptr<ProfilesDialog> m_profilesDialog;
    std::vector<Action> m_pendingActions;
    std::vector<GameEntry> m_games;
    std::string m_gameSearch;
    bool m_gamesDirty = false;
    bool m_gamesScanning = false;
    bool m_rescanning = false;
    std::vector<GameEntry> m_nextGames;
    uint64_t m_scanIndicatorTime = 0;
    uint64_t m_scanReadingSince = 0;
    float m_scanIndicatorShown = 0.0f;
    float m_cpuBackendWidth = 0.0f;
    std::vector<size_t> m_shownGames;
    bool m_shownDirty = false;
    size_t m_gameColumns = 0;
    float m_gameRowHeight = 0.0f;
    size_t m_firstGameRow = 0;
    size_t m_lastGameRow = 0;
    std::unordered_map<std::string, uint64_t> m_loadedIcons;
    uint64_t m_iconUse = 0;
    bool m_iconsPending = false;
    bool m_iconNow = false;
    int m_iconSize = 0;
    int m_appliedIconSize = 0;
    Rml::Vector2i m_fitGridViewport{};
    int m_pendingIconSize = 0;
    uint64_t m_iconSizeChanged = 0;
    uint64_t m_shaderProgressFinished = 0;
    std::string m_shaderProgressText;
    float m_listScrollBar = 0.0f;
    bool m_fitWindow = true;
    Rml::Element * m_selectedGame = nullptr;
    std::string m_selectedPath;
    uint64_t m_selectedProgramId = 0;
    Rml::Element * m_pendingGameMenu = nullptr;
    std::optional<Rml::Vector2f> m_gameMenuPoint;
    std::string m_menuGame;
    uint64_t m_menuGameProgram = 0;
    std::vector<InputRecordings::Entry> m_menuGameRecordings;
    std::vector<InputRecordings::Entry> m_recordings; // of the running game
    std::vector<SaveBackupInfo> m_menuSaveBackups;
    Rml::Element * m_pendingSelectMenu = nullptr;
    std::string m_pendingGame;
    int32_t m_pendingProgramIndex = 0;
    InputMovie m_pendingMovie;
    LaunchOptions m_launchOptions;
    enum class CaptureState { Idle, Ready, Recording, Finished };
    CaptureState m_captureState = CaptureState::Idle;
    uint64_t m_captureNoticeUntil = 0;
    uint64_t m_capturePollAt = 0;
    bool m_hadSessionError = false;
    bool m_launchReady = false;
    bool m_gameShown = false;
    bool m_rescanGames = false;
    PixelRect m_gameArea{};
    PlayTime m_playTime;
    GameDirectoryWatcher m_watcher;
    DiscordPresence m_discord;
    uint64_t m_playingProgram = 0;
    EmulatorSession::Phase m_phase = EmulatorSession::Phase::Idle;
    Panel m_panel = Panel::RomBrowser;
    bool m_menuDirty = true;
    unsigned m_hotkeyRevision = 0;
    uint64_t m_lastMeasure = 0;
    std::string m_speedText;
    int m_hiddenFrame = 0;
    uint64_t m_mouseMovedAt = 0;
    bool m_mouseHidden = false;
    enum class Hidden
    {
        Nothing,
        Interface,
        Fullscreen,
    };
    Hidden m_hiddenBy = Hidden::Nothing;
    bool m_hintDue = false;
    uint64_t m_hintUntil = 0;
    uint64_t m_versionCopiedUntil = 0;
    bool m_hideUi = false;
    bool m_applyStartOptions = false;
    bool m_quit = false;
};
