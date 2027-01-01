#include "advanced_dialog.h"
#include "hotkeys.h"
#include "rml_events.h"
#include "settings_controls.h"
#include "scaling_filters.h"
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/StringUtilities.h>
#include <algorithm>
#include <cstdlib>
#include <nxemu/ui/i18n/translation.h>
#include <string_view>
#include <nxemu-core/settings/accuracy_settings.h>
#include <nxemu-core/settings/core_settings.h>
#include <nxemu-audio/audio_settings_identifiers.h>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include <nxemu-module-spec/audio.h>
#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/video.h>
#include <nxemu-input/input_settings_identifiers.h>
#include <nxemu-loader/loader_settings_identifiers.h>
#include <nxemu-os/os_settings_identifiers.h>
#include <nxemu-os/os_types.h>
#include <nxemu-video/video_settings_identifiers.h>
#include <nxemu/ui/emulation/emulator_session.h>
#include <nxemu/ui/host/ui_window.h>
#include <nxemu/settings/ui_identifiers.h>
#include <nxemu/settings/ui_settings.h>

using namespace SettingsControls;

namespace
{
constexpr const char * kTabs[] = {"graphics", "system", "application", "shortcuts"};
constexpr const char * kDebugTabs[] = {"debug-accuracy", "debug-graphics", "debug-system", "debug-applets", "debug-overlay", "debug-log"};
constexpr const char * kHotkeyPrefix = "hotkey:";
constexpr const char * kTogglePrefix = "toggle:";
constexpr const char * kTabPrefix = "tab:";
constexpr const char * kDefaultAudioDevice = "auto";
constexpr int kSpeedMin = 25; // of the limit, in percent of the console's speed
constexpr int kSpeedMax = 300;

// Where a switch keeps its value.
enum class Store
{
    Module,     // a setting of a module
    Core,       // a setting of NXEmu's core, saved apart
    Interface,  // a setting of the interface, saved with the others of the interface
};

// A switch of the page.
struct Toggle
{
    const char * id;
    const char * setting;
    Store store;
    bool live; // a running game takes the change; otherwise it reads the setting when it starts
    bool invert = false; // visual switch is ON when the stored setting is false
};

constexpr Toggle kToggles[] = {
    {"gpu-sync", NXVideoSetting::SystemGpuCommandSynchronization, Store::Module, true},
    {"split-gpu-thread", NXVideoSetting::SystemSplitGpuThread, Store::Module, false},
    {"strict-compute", NXVideoSetting::SystemStrictComputeOrdering, Store::Module, true},
    {"untracked-writes", NXVideoSetting::SystemSkipUntrackedStoreReadback, Store::Module, false},
    {"copy-back-textures", NXVideoSetting::SystemCopyBackCpuReadTextures, Store::Module, false},
    {"reactive-flushing", NXVideoSetting::SystemEnableReactiveFlushing, Store::Module, false},
    {"background-readbacks", NXVideoSetting::SystemBackgroundGpuReadbacks, Store::Module, true},
    {"skip-readback-wait", NXVideoSetting::SystemSkipReadbackWait, Store::Module, true},
    {"feedback-loops", NXVideoSetting::SystemBarrierFeedbackLoops, Store::Module, false, true},
    {"fast-shader-math", NXVideoSetting::SystemFastShaderMath, Store::Module, false},
    {"skip-conditional-render-wait", NXVideoSetting::SystemSkipConditionalRenderWait, Store::Module, false},
    {"fast-gpu-time", NXVideoSetting::SystemFastGPUTime, Store::Module, true},
    {"video-framerate", NXVideoSetting::SystemSyncToFramerateOfVideoPlayback, Store::Module, false},
    {"disk-cache", NXVideoSetting::SystemUseDiskPipelineCache, Store::Module, false},
    {"record-recipes", NXVideoSetting::RecordShaderRecipes, Store::Module, false},
    {"driver-cache", NXVideoSetting::SystemUseVulkanPipelineCache, Store::Module, false},
    {"dump-shaders", NXVideoSetting::DumpShaders, Store::Module, false},
    {"async-shaders", NXVideoSetting::SystemUseAsynchronousShaderBuilding, Store::Module, false},
    {"async-gpu", NXVideoSetting::SystemUseAsynchronousGPUEmulation, Store::Module, false},
    {"async-present", NXVideoSetting::SystemEnableAsynchronousPresentation, Store::Module, false},
    {"max-clocks", NXVideoSetting::SystemForceMaximumClocks, Store::Module, false},
    {"limit", NXOsSetting::UseSpeedLimit, Store::Module, true},
    {"multicore", NXOsSetting::SystemUseMultiCore, Store::Module, false},
    {"cpu-hle", NXOsSetting::SystemCpuHleSynchronization, Store::Module, false},
    {"aot-tier", NXCpuSetting::CpuoptAotTier, Store::Module, false},
    {"aot-hle", NXCpuSetting::CpuoptAotRecomp, Store::Module, false},
    {"native-zstd", NXOsSetting::SystemNativeZstd, Store::Module, false},
    {"find-nvn", NXLoaderSetting::FindNvnFunctions, Store::Module, false},
    {"vibration", NXInputSetting::SystemVibrationEnabled, Store::Module, true},
    {"accurate-vibration", NXInputSetting::SystemEnableAccurateVibrations, Store::Module, true},
    {"direct-keyboard", NXOsSetting::SystemKeyboardEnabled, Store::Module, true},
    {"airplane-mode", NXOsSetting::AirplaneMode, Store::Module, true},
    {"start-fullscreen", NXUISetting::StartGamesInFullscreen, Store::Interface, true},
    {"start-ui-hidden", NXUISetting::StartGamesWithUiHidden, Store::Interface, true},
    {"confirm-stop", NXUISetting::ConfirmBeforeStopping, Store::Interface, true},
    {"discord", NXUISetting::EnableDiscordPresence, Store::Interface, true},
    {"debug-settings", NXCoreSetting::DebugSettingsEnabled, Store::Core, false},
    {"cpu-backend-info", NXUISetting::ShowCpuBackend, Store::Interface, true},
    {"log-console", NXCoreSetting::ShowLogConsole, Store::Core, true},
    {"debug-asserts", NXCoreSetting::UseDebugAsserts, Store::Core, true},
    {"recompiler-log", NXCpuSetting::RecordRecompilerAsm, Store::Module, true},
    {"perf-history", NXUISetting::PerformanceHistory, Store::Interface, true},
    {"perf-range", NXUISetting::PerformanceRange, Store::Interface, true},
    {"perf-frame-time", NXUISetting::PerformanceFrameTime, Store::Interface, true},
    {"perf-longest", NXUISetting::PerformanceLongest, Store::Interface, true},
    {"perf-speed", NXUISetting::PerformanceSpeed, Store::Interface, true},
    {"perf-processor", NXUISetting::PerformanceProcessor, Store::Interface, true},
    {"perf-memory", NXUISetting::PerformanceMemory, Store::Interface, true},
    {"perf-frame-graph", NXUISetting::PerformanceFrameGraph, Store::Interface, true},
    {"perf-lows", NXUISetting::PerformanceLows, Store::Interface, true},
    {"perf-gpu-time", NXUISetting::PerformanceGpuTime, Store::Interface, true},
    {"perf-graphics", NXUISetting::PerformanceGraphics, Store::Interface, true},
    {"perf-system", NXUISetting::PerformanceSystem, Store::Interface, true},
    {"perf-hardware", NXUISetting::PerformanceHardware, Store::Interface, true},
};

struct GpuBehavior
{
    const char * id;
    GpuAccuracyFeature feature;
};

constexpr GpuBehavior kGpuBehaviors[] = {
    {"custom-check-modified-textures", GpuAccuracyFeature::CheckModifiedTextures},
    {"custom-wait-for-async-flush", GpuAccuracyFeature::WaitForAsyncFlush},
    {"custom-precise-occlusion-queries", GpuAccuracyFeature::PreciseOcclusionQueries},
    {"custom-accurate-conditional-rendering", GpuAccuracyFeature::AccurateConditionalRendering},
    {"custom-resume-query-counters", GpuAccuracyFeature::ResumeQueryCounters},
    {"custom-use-calculated-index-bounds", GpuAccuracyFeature::UseCalculatedIndexBounds},
    {"custom-safe-dma-reads", GpuAccuracyFeature::SafeDmaReads},
    {"custom-exact-readback", GpuAccuracyFeature::ExactReadback},
    {"custom-fences-wait-for-gpu-thread", GpuAccuracyFeature::FencesWaitForGpuThread},
    {"custom-patches-wait-for-gpu-fences", GpuAccuracyFeature::PatchesWaitForGpuFences},
};

// A list of the page whose setting is a number.
struct List
{
    const char * id;
    const char * setting;
    bool live;
    Choices (*choices)();
    bool interface = false; // saved with the settings of the interface
    bool offersUseSystemSetting = false;
};

Choices Accuracies()
{
    Choices choices = {
        Numbered(Tr("Automatic"), static_cast<int>(GpuAccuracy::Automatic), Tr("Use the recommended settings for this game.")),
        Numbered(Tr("Normal"), static_cast<int>(GpuAccuracy::Normal), Tr("The fastest. Most games look right; particles often do not.")),
        Numbered(Tr("High"), static_cast<int>(GpuAccuracy::High), Tr("What some games need to look right. Some need it from their start.")),
        Numbered(Tr("Extreme"), static_cast<int>(GpuAccuracy::Extreme), Tr("Slow: to look for a fault.")),
    };
    if (SettingsStore::GetInstance().DebugSettingsEnabled())
    {
        choices.push_back(Numbered(Tr("Custom"), static_cast<int>(GpuAccuracy::Custom), Tr("The behaviors chosen in the debug settings.")));
    }
    return choices;
}

// In the order the video module numbers them.
Choices MemoryReads()
{
    return {
        Numbered(Tr("As the accuracy level"), static_cast<int>(DmaAccuracy::Default), Tr("Safe when the accuracy level is High or Extreme.")),
        Numbered(Tr("Unsafe"), static_cast<int>(DmaAccuracy::Unsafe), Tr("Faster.")),
        Numbered(Tr("Safe"), static_cast<int>(DmaAccuracy::Safe), Tr("Steadier: it fixes some games.")),
    };
}

Choices AstcDecodings()
{
    return {
        Numbered(Tr("Processor"), static_cast<int>(AstcDecodeMode::Cpu), Tr("The slowest, and the safest.")),
        Numbered(Tr("Graphics device"), static_cast<int>(AstcDecodeMode::Gpu), Tr("The usual choice.")),
        Numbered(Tr("Processor, in the background"), static_cast<int>(AstcDecodeMode::CpuAsynchronous), Tr("No stutter, but textures show wrong until they are decoded.")),
    };
}

Choices AstcRecompressions()
{
    return {
        Numbered(Tr("None"), static_cast<int>(AstcRecompression::Uncompressed), Tr("The best picture, and the most memory.")),
        Numbered(Tr("BC1 (low quality)"), static_cast<int>(AstcRecompression::Bc1), Tr("The least memory.")),
        Numbered(Tr("BC3 (medium quality)"), static_cast<int>(AstcRecompression::Bc3), Tr("Less memory.")),
        Numbered(Tr("BC7 (high quality)"), static_cast<int>(AstcRecompression::Bc7), Tr("As much memory as BC3, with a picture closer to the original.")),
    };
}

Choices InputLagModes()
{
    return {
        Numbered(Tr("Minimal"), static_cast<int>(InputLagMode::Minimal), Tr("No picture in reserve: when one is more than half a frame late, the one before it is shown again.")),
        Numbered(Tr("Balanced"), static_cast<int>(InputLagMode::Balanced), Tr("One picture in reserve, so that one up to a frame late is not seen. A little more lag than Minimal.")),
        Numbered(Tr("Normal"), static_cast<int>(InputLagMode::Normal), Tr("The most in reserve, for games that are often late, and the most lag.")),
    };
}

Choices VramUsages()
{
    return {
        Numbered(Tr("Conservative"), static_cast<int>(VramUsageMode::Conservative), Tr("Leaves memory to the other applications.")),
        Numbered(Tr("Aggressive"), static_cast<int>(VramUsageMode::Aggressive), Tr("Takes what there is: other applications can slow down. No effect on graphics built into the processor.")),
    };
}

Choices GraphicsApis()
{
    return {
#ifdef __APPLE__
        Numbered("Metal", static_cast<int>(RendererBackend::Metal), Tr("The default on macOS. Draws with Metal directly.")),
        Numbered("Vulkan (MoltenVK)", static_cast<int>(RendererBackend::Vulkan), Tr("Compatibility fallback through MoltenVK.")),
#else
        Numbered("Vulkan", static_cast<int>(RendererBackend::Vulkan), Tr("The usual choice.")),
#endif
    };
}

Choices VideoDecodings()
{
    return {
        Numbered(Tr("Graphics device"), static_cast<int>(NvdecEmulation::Gpu), Tr("The fastest in most cases.")),
        Numbered(Tr("Processor"), static_cast<int>(NvdecEmulation::Cpu), Tr("When the graphics device shows videos wrong.")),
        Numbered(Tr("None"), static_cast<int>(NvdecEmulation::Off), Tr("Videos stay black.")),
    };
}

Choices ProcessorEngines()
{
    Choices choices = {
        Numbered(Tr("Translated (Dynarmic)"), static_cast<int>(CpuBackend::Dynarmic), Tr("The code is translated for this computer's processor. Runs every game.")),
    };
    if (SettingsStore::GetInstance().GetDefaultInt(NXCpuSetting::SystemCpuBackend) == static_cast<int>(CpuBackend::Nce))
    {
        choices.insert(choices.begin(), Numbered(Tr("Native (NCE)"), static_cast<int>(CpuBackend::Nce), Tr("The code runs as it is on this computer's processor. The fastest; the games it cannot run are translated.")));
    }
    return choices;
}

Choices ProcessorAccuracies()
{
    return {
        Numbered(Tr("Automatic"), static_cast<int>(CpuAccuracy::Auto), Tr("The usual choice.")),
        Numbered(Tr("Accurate"), static_cast<int>(CpuAccuracy::Accurate), Tr("Slower: for a game that misbehaves.")),
        Numbered(Tr("Fast approximation"), static_cast<int>(CpuAccuracy::Unsafe), Tr("Faster, and some games break.")),
    };
}

Choices Memories()
{
    return {
        Numbered(Tr("4 GB"), static_cast<int>(MemoryLayout::Memory_4Gb), Tr("What the console has.")),
        Numbered(Tr("6 GB"), static_cast<int>(MemoryLayout::Memory_6Gb), Tr("For mods that need more console memory.")),
        Numbered(Tr("8 GB"), static_cast<int>(MemoryLayout::Memory_8Gb), Tr("For mods that need more than the console has. Nothing gained otherwise.")),
    };
}

Choices AppletModes()
{
    return {
        Numbered(Tr("Custom frontend"), static_cast<int>(AppletMode::HLE), Tr("NXEmu's own version of the applet.")),
        Numbered(Tr("Real applet"), static_cast<int>(AppletMode::LLE), Tr("The console's applet, from the installed firmware.")),
    };
}

Choices OverlayStyles()
{
    return {Numbered(Tr("Compact"), 0, {}), Numbered(Tr("Normal"), 1, {})};
}

Choices OverlaySizes()
{
    Choices choices;
    for (const int value : {75, 100, 125, 150, 175, 200})
        choices.push_back(Numbered(std::to_string(value) + "%", value, {}));
    return choices;
}
Choices OverlayRates()
{
    Choices choices;
    for (const int value : {1, 2, 4, 10})
        choices.push_back(Numbered(std::to_string(value), value, {}));
    return choices;
}
Choices OverlayLengths()
{
    Choices choices;
    for (const int value : {10, 20, 30, 45, 60})
        choices.push_back(Numbered(std::to_string(value), value, {}));
    return choices;
}

constexpr List kLists[] = {
    {"accuracy", NXCoreSetting::SystemGpuAccuracy, true, Accuracies, false, true},
    {"debug-accuracy", NXCoreSetting::SystemGpuAccuracy, true, Accuracies, false, true},
    {"dma", NXCoreSetting::SystemDmaAccuracy, true, MemoryReads, false, true},
    {"astc", NXVideoSetting::SystemAstcDecodeMode, false, AstcDecodings},
    {"astc-recompression", NXVideoSetting::SystemASTCRecompressionMethod, false, AstcRecompressions},
    {"input-lag", NXVideoSetting::SystemInputLagMode, true, InputLagModes},
    {"vram", NXVideoSetting::SystemVRAMUsageMode, false, VramUsages},
    {"graphics-api", NXVideoSetting::GraphicsAPI, false, GraphicsApis},
    {"nvdec", NXVideoSetting::SystemNvdecEmulation, false, VideoDecodings},
    {"cpu-backend", NXCpuSetting::SystemCpuBackend, false, ProcessorEngines},
    {"cpu-accuracy", NXCpuSetting::SystemCpuAccuracy, false, ProcessorAccuracies},
    {"memory", NXOsSetting::SystemMemoryLayout, false, Memories},
    {"applet-cabinet", NXOsSetting::CabinetAppletMode, false, AppletModes},
    {"applet-controller", NXOsSetting::ControllerAppletMode, false, AppletModes},
    {"applet-data-erase", NXOsSetting::DataEraseAppletMode, false, AppletModes},
    {"applet-error", NXOsSetting::ErrorAppletMode, false, AppletModes},
    {"applet-net-connect", NXOsSetting::NetConnectAppletMode, false, AppletModes},
    {"applet-player-select", NXOsSetting::PlayerSelectAppletMode, false, AppletModes},
    {"applet-swkbd", NXOsSetting::SwkbdAppletMode, false, AppletModes},
    {"applet-mii-edit", NXOsSetting::MiiEditAppletMode, false, AppletModes},
    {"applet-web", NXOsSetting::WebAppletMode, false, AppletModes},
    {"applet-shop", NXOsSetting::ShopAppletMode, false, AppletModes},
    {"applet-photo-viewer", NXOsSetting::PhotoViewerAppletMode, false, AppletModes},
    {"applet-offline-web", NXOsSetting::OfflineWebAppletMode, false, AppletModes},
    {"applet-login-share", NXOsSetting::LoginShareAppletMode, false, AppletModes},
    {"applet-wifi-web-auth", NXOsSetting::WifiWebAuthAppletMode, false, AppletModes},
    {"applet-my-page", NXOsSetting::MyPageAppletMode, false, AppletModes},
    {"perf-style", NXUISetting::PerformanceStyle, true, OverlayStyles, true},
    {"perf-size", NXUISetting::PerformanceSize, true, OverlaySizes, true},
    {"perf-rate", NXUISetting::PerformanceRate, true, OverlayRates, true},
    {"perf-length", NXUISetting::PerformanceHistoryLength, true, OverlayLengths, true},
};

// In the order the audio engines are numbered.
constexpr const char * kAudioEngines[] = {TrMark("Automatic"), "Cubeb", "SDL", TrMark("None (no sound)")};

bool IsDisabledDebugSetting(const char * setting)
{
    const SettingsStore & store = SettingsStore::GetInstance();
    return store.IsDebugSetting(setting) && !store.DebugSettingsEnabled();
}

bool Get(const Toggle & toggle, const SettingsContext & settings)
{
    return settings.GetBool(toggle.setting);
}

const GpuBehavior * FindGpuBehavior(std::string_view id)
{
    const auto behavior = std::find_if(std::begin(kGpuBehaviors), std::end(kGpuBehaviors),
                                       [id](const GpuBehavior & candidate) { return candidate.id == id; });
    return behavior != std::end(kGpuBehaviors) ? behavior : nullptr;
}

// Custom is the accuracy level of this page itself, not one a game takes from the system.
bool CustomGpuBehaviorsEditable(const SettingsContext & settings)
{
    return settings.GetInt(NXCoreSetting::SystemGpuAccuracy) == static_cast<int>(GpuAccuracy::Custom) &&
           SettingsStore::GetInstance().DebugSettingsEnabled();
}

int ShownListValue(const List & list, const SettingsContext & settings)
{
    const int value = settings.GetInt(list.setting);
    const bool hiddenCustom = std::string_view(list.setting) == NXCoreSetting::SystemGpuAccuracy &&
                              value == static_cast<int>(GpuAccuracy::Custom) && !SettingsStore::GetInstance().DebugSettingsEnabled();
    return hiddenCustom ? static_cast<int>(GpuAccuracy::Automatic) : value;
}

// A switch that does nothing with the current value of another setting: shown off and locked.
bool Inapplicable(const Toggle & toggle, const SettingsContext & settings)
{
    const std::string_view id = toggle.id;
    if (id == "aot-tier" || id == "aot-hle")
    {
#if defined(_M_X64) || defined(__x86_64__)
        const CpuAccuracy accuracy = static_cast<CpuAccuracy>(settings.GetInt(NXCpuSetting::SystemCpuAccuracy));
        return (accuracy != CpuAccuracy::Auto && accuracy != CpuAccuracy::Unsafe) ||
               (id == "aot-hle" && !settings.GetBool(NXCpuSetting::CpuoptAotTier));
#else
        return true;
#endif
    }
    if (id == "cpu-hle")
    {
        return !settings.GetBool(NXOsSetting::SystemUseMultiCore);
    }
    if (id == "background-readbacks")
    {
        const auto api = static_cast<RendererBackend>(settings.GetInt(NXVideoSetting::GraphicsAPI));
        return !BackgroundGpuReadbacksSupported(api, settings.GetBool(NXVideoSetting::SystemEnableReactiveFlushing));
    }
    if (id == "skip-readback-wait")
    {
        const auto api = static_cast<RendererBackend>(settings.GetInt(NXVideoSetting::GraphicsAPI));
        return !SkipReadbackWaitSupported(api, settings.GetBool(NXVideoSetting::SystemEnableReactiveFlushing),
                                          settings.GetBool(NXVideoSetting::SystemBackgroundGpuReadbacks), IsGpuReadbackExact(settings.IsGame()));
    }
    if (id == "fast-shader-math" || id == "skip-conditional-render-wait" || id == "dump-shaders")
    {
        return settings.GetInt(NXVideoSetting::GraphicsAPI) != static_cast<int>(RendererBackend::Vulkan);
    }
    return false;
}

void Set(const Toggle & toggle, bool value, SettingsContext & settings)
{
    switch (toggle.store)
    {
    case Store::Interface:
        settings.SetBool(toggle.setting, value);
        SaveUISetting();
        break;
    case Store::Core:
        settings.SetBool(toggle.setting, value);
        SaveCoreSetting();
        break;
    case Store::Module: settings.SetBool(toggle.setting, value); break;
    }
}

void CollectDevice(const char * device, void * userData)
{
    static_cast<std::vector<std::string> *>(userData)->emplace_back(device);
}
} // namespace

AdvancedDialog::AdvancedDialog(UiWindow & window, EmulatorSession & session, SettingsContext & settings, const std::filesystem::path & assetDir, OpenSettingsPage openPage) :
    Dialog(window, assetDir / "advanced_dialog.rml", kSettingsNarrowBelow, kSettingsWidth, kSettingsHeight),
    m_session(session),
    m_settings(settings),
    m_openPage(std::move(openPage))
{
}

void AdvancedDialog::ShowPage(SettingsPage page)
{
    m_debug = page == SettingsPage::Debug && coreSettings.debugSettingsEnabled;
    if (IsVisible())
    {
        m_hotkeyAsked = -1;
        m_hotkeyNote.clear();
        Document()->SetClass("confirm-defaults", false);
        ShowTab();
        ShowHotkeys();
    }
    else
    {
        Show();
    }
}

void AdvancedDialog::RefreshLanguage()
{
    if (!IsVisible())
    {
        return;
    }
    RefreshTranslation();
    SetTitle(m_settings.Title());
    FillLists();
    ShowValues();
    m_changes.clear();
}

void AdvancedDialog::OnOpen()
{
    SetTitle(m_settings.Title());
    m_running = m_session.IsRunning();
    m_logFilterLeft = false;
    if (m_settings.IsGame() && (m_tab == "application" || m_tab == "shortcuts")) m_tab = "graphics";
    if (m_settings.IsGame() && (m_debugTab == "debug-log" || m_debugTab == "debug-overlay")) m_debugTab = "debug-graphics";
    m_hotkeyAsked = -1;
    m_hotkeyNote.clear();
    FillLists();
    ShowTab();
    ShowValues();
    // Filling the controls is not the user changing them.
    m_changes.clear();
    UiEvents::Listen(Document(), "change", [this](Rml::Event & event) {
        const std::string id = event.GetTargetElement()->GetId();
        // Typing only edits the filter: it is taken when the field is left
        // or validated.
        if (id != "log-filter")
        {
            m_changes.push_back(id);
        }
        else if (event.GetParameter<bool>("linebreak", false))
        {
            m_logFilterLeft = true;
        }
    });
    UiEvents::Listen(Document()->GetElementById("log-filter"), "blur", [this](Rml::Event &) { m_logFilterLeft = true; });
    // A press anywhere but on the shortcut that waits for its key gives it up.
    UiEvents::Listen(Document(), "mousedown", [this](Rml::Event & event) {
        Rml::Element * button = UiEvents::ClosestWithClass(event.GetTargetElement(), "hotkey");
        if (m_hotkeyAsked >= 0 && (button == nullptr || !button->IsClassSet("asking")))
        {
            m_hotkeyAsked = -1;
            m_hotkeyNote.clear();
            ShowHotkeys();
        }
    });
}

void AdvancedDialog::OnUpdate()
{
    std::vector<std::string> changes;
    changes.swap(m_changes);
    for (const std::string & id : changes)
    {
        ApplyChange(id);
    }
    if (m_logFilterLeft)
    {
        m_logFilterLeft = false;
        ApplyLogFilter();
    }
    if (m_running != m_session.IsRunning())
    {
        m_running = !m_running;
        ShowValues();
    }
}

void AdvancedDialog::OnCommand(const std::string & command)
{
    if (m_settings.InheritCommand(command, [this](const char * setting) { return CanChange(setting); }))
    {
        m_unsaved = true;
        FillLists();
        m_changes.clear();
        ShowValues();
        return;
    }
    SettingsPage page;
    if (SettingsPageOf(command, page))
    {
        if (page == SettingsPage::Advanced || page == SettingsPage::Debug)
        {
            ApplyLogFilter();
            ShowPage(page);
            return;
        }
        if (m_openPage(page))
        {
            OnCloseRequested();
        }
    }
    else if (command.rfind(kTabPrefix, 0) == 0)
    {
        if (m_settings.IsGame() && (command == "tab:application" || command == "tab:shortcuts" || command == "tab:debug-log" || command == "tab:debug-overlay")) return;
        const std::string tab = command.substr(std::string(kTabPrefix).size());
        (std::find(std::begin(kDebugTabs), std::end(kDebugTabs), tab) != std::end(kDebugTabs) ? m_debugTab : m_tab) = tab;
        ShowTab();
    }
    else if (command.rfind("clear-keyboard:", 0) == 0 || command.rfind("clear-gamepad:", 0) == 0)
    {
        const bool gamepad = command.rfind("clear-gamepad:", 0) == 0;
        const int index = std::atoi(command.c_str() + (gamepad ? 14 : 15));
        if (index < 0 || index >= static_cast<int>(std::size(Hotkeys::kAll)))
        {
            return;
        }
        const HotkeyId id = Hotkeys::kAll[index].id;
        if (gamepad)
        {
            Hotkeys::SetGamepad(id, {});
        }
        else
        {
            Hotkeys::Set(id, {});
        }
        m_hotkeyAsked = -1;
        m_hotkeyNote.clear();
        ShowHotkeys();
    }
    else if (command.rfind(kHotkeyPrefix, 0) == 0 || command.rfind("gamepad:", 0) == 0)
    {
        // A second click on the shortcut that waits gives it up.
        const bool gamepad = command.rfind("gamepad:", 0) == 0;
        const int asked = std::atoi(command.c_str() + (gamepad ? 8 : std::string(kHotkeyPrefix).size()));
        m_hotkeyAsked = (asked == m_hotkeyAsked && gamepad == m_hotkeyGamepad) || asked < 0 || asked >= static_cast<int>(std::size(Hotkeys::kAll)) ? -1 : asked;
        m_hotkeyGamepad = gamepad;
        m_hotkeyDevice = 0;
        if (gamepad && m_hotkeyAsked >= 0 && !Hotkeys::kAll[m_hotkeyAsked].inGame)
        {
            m_hotkeyAsked = -1;
        }
        m_hotkeyNote.clear();
        ShowHotkeys();
    }
    else if (command.rfind(kTogglePrefix, 0) == 0)
    {
        const std::string id = command.substr(std::string(kTogglePrefix).size());
        if (const GpuBehavior * behavior = FindGpuBehavior(id))
        {
            if (CustomGpuBehaviorsEditable(m_settings))
            {
                ToggleCustomGpuBehavior(behavior->feature, m_settings.IsGame());
                m_unsaved = true;
                ShowValues();
            }
            return;
        }
        const auto toggle = std::find_if(std::begin(kToggles), std::end(kToggles), [&id](const Toggle & candidate) { return id == candidate.id; });
        if (toggle != std::end(kToggles) && (!m_settings.IsGame() || toggle->store == Store::Module) && (toggle->live || !m_running) &&
            !Inapplicable(*toggle, m_settings) && !IsDisabledDebugSetting(toggle->setting))
        {
            if (std::string_view(toggle->setting) == NXCoreSetting::DebugSettingsEnabled && Get(*toggle, m_settings))
            {
                // Once disabled, saving keeps what was last saved for them.
                ApplyLogFilter();
                m_session.FlushSettings();
                m_unsaved = false;
            }
            Set(*toggle, !Get(*toggle, m_settings), m_settings);
            Document()->SetClass("debug-settings-enabled", coreSettings.debugSettingsEnabled);
            m_unsaved = m_unsaved || toggle->store == Store::Module;
            if (std::string_view(toggle->setting) == NXCoreSetting::DebugSettingsEnabled)
            {
                // Custom is offered only with the debug settings.
                FillLists();
                m_changes.clear();
            }
            ShowValues();
        }
    }
    else if (command == "defaults" || command == "defaults-keep")
    {
        // Asked first: there is no going back.
        Document()->SetClass("confirm-defaults", command == "defaults");
    }
    else if (command == "defaults-confirmed")
    {
        Document()->SetClass("confirm-defaults", false);
        RestoreDefaults();
    }
}

void AdvancedDialog::OnCloseRequested()
{
    ApplyLogFilter();
    if (m_unsaved)
    {
        m_unsaved = false;
        m_session.FlushSettings();
    }
    Close();
}

void AdvancedDialog::FillLists()
{
    SettingsContext & settings = m_settings;
#ifndef __APPLE__
    // Only macOS has a choice of graphics API.
    if (Rml::Element * row = Document()->GetElementById("graphics-api-row"); row != nullptr && row->GetParentNode() != nullptr)
    {
        row->GetParentNode()->RemoveChild(row);
    }
#endif
    for (const List & list : kLists)
    {
        Choices choices = list.choices();
        if (list.offersUseSystemSetting && m_settings.IsGame())
        {
            choices.insert(choices.begin(), Numbered(Tr("Use system setting"), UseSystemSetting, Tr("As chosen in the settings of NXEmu.")));
        }
        // A value that is no longer offered gives way to the usual one.
        const std::string value = std::to_string(ShownListValue(list, settings));
        if (!m_settings.IsGame() && !IsDisabledDebugSetting(list.setting) &&
            std::none_of(choices.begin(), choices.end(), [&value](const Choice & choice) { return choice.value == value; }))
        {
            settings.SetInt(list.setting, settings.GetDefaultInt(list.setting));
            m_unsaved = true;
            if (list.interface)
            {
                SaveUISetting();
            }
        }
        Fill(Select(Document(), list.id), choices, std::to_string(ShownListValue(list, settings)));
    }

    // The engines this computer has, and the microphones of the one chosen.
    const int engine = settings.GetInt(NXAudioSetting::SinkId);
    std::vector<uint32_t> engines(std::size(kAudioEngines));
    uint32_t engineCount = 0;
    std::vector<std::string> inputs;
    if (m_session.IsValid())
    {
        IAudio & audio = m_session.Modules().Audio();
        audio.GetSinkIds(engines.data(), static_cast<uint32_t>(engines.size()), &engineCount);
        audio.GetDeviceListForSink(static_cast<uint32_t>(engine), true, CollectDevice, &inputs);
    }
    engines.resize(std::min<size_t>(engineCount, engines.size()));
    Choices choices;
    choices.push_back(Numbered(Tr(kAudioEngines[0]), 0, Tr("The one that suits this computer.")));
    for (const uint32_t id : engines)
    {
        if (id > 0 && id < std::size(kAudioEngines))
        {
            choices.push_back(Numbered(Tr(kAudioEngines[id]), static_cast<int>(id), {}));
        }
    }
    Fill(Select(Document(), "audio-engine"), choices, std::to_string(engine));

    const std::string input = settings.GetString(NXAudioSetting::InputDeviceId);
    choices.clear();
    choices.push_back({Tr("System default"), kDefaultAudioDevice, Tr("The one the computer records from.")});
    bool listed = input == kDefaultAudioDevice || input.empty();
    for (const std::string & device : inputs)
    {
        if (device != kDefaultAudioDevice)
        {
            choices.push_back({device, device, {}});
            listed = listed || device == input;
        }
    }
    if (!listed)
    {
        choices.push_back({Tr("%1 (not connected)", {input}), input, Tr("Games listen to the default of the computer until it is back.")});
    }
    Fill(Select(Document(), "audio-input"), choices, input.empty() ? kDefaultAudioDevice : input);

    const std::string output = settings.GetString(NXAudioSetting::OutputDeviceId);
    std::vector<std::string> outputs;
    if (m_session.IsValid())
    {
        m_session.Modules().Audio().GetDeviceListForSink(static_cast<uint32_t>(engine), false, CollectDevice, &outputs);
    }
    choices.clear();
    choices.push_back({Tr("System default"), kDefaultAudioDevice, Tr("The one the computer plays its sounds on.")});
    listed = output == kDefaultAudioDevice || output.empty();
    for (const std::string & device : outputs)
    {
        if (device != kDefaultAudioDevice)
        {
            choices.push_back({device, device, {}});
            listed = listed || device == output;
        }
    }
    if (!listed)
    {
        choices.push_back({Tr("%1 (not connected)", {output}), output, Tr("Games play on the default of the computer until it is back.")});
    }
    Fill(Select(Document(), "audio-device"), choices, output.empty() ? kDefaultAudioDevice : output);
}

bool AdvancedDialog::HandleKey(const SDL_KeyboardEvent & event)
{
    if (!IsVisible() || m_hotkeyAsked < 0)
    {
        return false;
    }
    const Shortcut shortcut = Shortcut::Of(event);
    // A modifier alone is the start of a shortcut.
    if (event.type != SDL_EVENT_KEY_DOWN || event.repeat || shortcut.key == SDLK_UNKNOWN)
    {
        return true;
    }
    const Hotkeys::Info & asked = Hotkeys::kAll[m_hotkeyAsked];
    if (!shortcut.ctrl && !shortcut.alt && !shortcut.shift && (shortcut.key == SDLK_DELETE || shortcut.key == SDLK_BACKSPACE))
    {
        if (m_hotkeyGamepad)
        {
            Hotkeys::SetGamepad(asked.id, {});
        }
        else
        {
            Hotkeys::Set(asked.id, {});
        }
        m_hotkeyAsked = -1;
        m_hotkeyNote.clear();
        ShowHotkeys();
        return true;
    }
    if (m_hotkeyGamepad)
    {
        if (shortcut.key == SDLK_ESCAPE)
        {
            m_hotkeyAsked = -1;
        }
        ShowHotkeys();
        return true;
    }
    if (!Hotkeys::Usable(shortcut))
    {
        m_hotkeyNote = Tr("A shortcut is a function key, or a key with %1 or Alt.", {CommandKeyboard() ? "Cmd" : "Ctrl"});
    }
    else if (const Hotkeys::Info * holder = Hotkeys::Holder(shortcut, asked.id))
    {
        m_hotkeyNote = Tr("%1 is already the shortcut of \"%2\".", {shortcut.Label(), Tr(holder->label)});
    }
    else
    {
        Hotkeys::Set(asked.id, shortcut);
        m_hotkeyAsked = -1;
        m_hotkeyNote.clear();
    }
    ShowHotkeys();
    return true;
}

// The shortcuts, each on a button that asks for its key.
void AdvancedDialog::ShowHotkeys()
{
    const auto binding = [this](int index, bool gamepad) {
        const HotkeyId id = Hotkeys::kAll[index].id;
        const bool asking = index == m_hotkeyAsked && gamepad == m_hotkeyGamepad;
        const bool assigned = gamepad ? Hotkeys::GetGamepad(id).buttons != 0 : Hotkeys::Get(id).key != SDLK_UNKNOWN;
        const std::string label = asking      ? (gamepad ? Tr("Press the buttons...") : Tr("Press the keys..."))
                                  : !assigned ? Tr("Not assigned")
                                  : gamepad   ? Hotkeys::GetGamepad(id).Label()
                                              : Hotkeys::Get(id).Label();
        return "<div class=\"hotkey-binding\"><button class=\"row-button hotkey" + std::string(asking ? " asking" : "") + "\" data-command=\"" +
               (gamepad ? "gamepad:" : kHotkeyPrefix) + std::to_string(index) + "\">" + Rml::StringUtilities::EncodeRml(label) +
               "</button><button class=\"hotkey-clear\" data-command=\"clear-" + (gamepad ? "gamepad:" : "keyboard:") + std::to_string(index) + "\" title=\"" +
               Rml::StringUtilities::EncodeRml(Tr("Clear shortcut")) + "\"" + (assigned ? "" : " disabled") + ">&#xD7;</button></div>";
    };
    std::string application;
    std::string game = "<div class=\"row hotkey-columns\"><div class=\"row-texts\"/><div class=\"hotkey\">" + Rml::StringUtilities::EncodeRml(Tr("Keyboard")) +
                       "</div><div class=\"hotkey\">" + Rml::StringUtilities::EncodeRml(Tr("Gamepad")) + "</div></div>";
    for (int index = 0; index < static_cast<int>(std::size(Hotkeys::kAll)); ++index)
    {
        const Hotkeys::Info & info = Hotkeys::kAll[index];
        (info.inGame ? game : application) += "<div class=\"row\"><div class=\"row-texts\"><div class=\"row-label\">" +
                                              Rml::StringUtilities::EncodeRml(Tr(info.label)) + "</div></div>" + binding(index, false) +
                                              (info.inGame ? binding(index, true) : "") + "</div>";
    }
    const auto show = [this](const char * id, const std::string & rml) {
        Rml::Element * element = Document()->GetElementById(id);
        if (element != nullptr && element->GetInnerRML() != rml)
        {
            element->SetInnerRML(rml);
        }
    };
    show("hotkeys-application", application);
    show("hotkeys-game", game);
    SetText("hotkey-note", Rml::StringUtilities::EncodeRml(m_hotkeyNote));
}

bool AdvancedDialog::HandleGamepad(const SDL_Event & event, const Hotkeys::GamepadShortcut & chord)
{
    if (!IsVisible() || m_hotkeyAsked < 0 || !m_hotkeyGamepad)
    {
        return false;
    }
    if (event.type == SDL_EVENT_JOYSTICK_REMOVED && event.jdevice.which == m_hotkeyDevice)
    {
        m_hotkeyDevice = 0;
    }
    if (event.type != SDL_EVENT_JOYSTICK_BUTTON_DOWN && event.type != SDL_EVENT_JOYSTICK_BUTTON_UP)
    {
        return false;
    }
    if (event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN && m_hotkeyDevice == 0)
    {
        m_hotkeyDevice = event.jbutton.which;
    }
    if (event.type != SDL_EVENT_JOYSTICK_BUTTON_UP || event.jbutton.which != m_hotkeyDevice || chord.buttons == 0)
    {
        return true;
    }
    const HotkeyId id = Hotkeys::kAll[m_hotkeyAsked].id;
    if (const Hotkeys::Info * holder = Hotkeys::GamepadHolder(chord, id))
    {
        m_hotkeyNote = Tr("%1 is already the shortcut of \"%2\".", {chord.Label(), Tr(holder->label)});
        m_hotkeyDevice = 0;
    }
    else
    {
        Hotkeys::SetGamepad(id, chord);
        m_hotkeyAsked = -1;
        m_hotkeyNote.clear();
    }
    ShowHotkeys();
    return true;
}

void AdvancedDialog::ShowTab()
{
    for (const char * tab : kTabs)
    {
        Document()->SetClass(std::string("tab-") + tab, !m_debug && m_tab == tab);
        SetClass(Document(), (std::string("tab-button-") + tab).c_str(), "selected", m_tab == tab);
    }
    for (const char * tab : kDebugTabs)
    {
        Document()->SetClass(std::string("tab-") + tab, m_debug && m_debugTab == tab);
        SetClass(Document(), (std::string("tab-button-") + tab).c_str(), "selected", m_debugTab == tab);
    }
    Document()->SetClass("page-debug", m_debug);
    SetClass(Document(), "category-advanced", "selected", !m_debug);
    SetClass(Document(), "category-debug", "selected", m_debug);
}

void AdvancedDialog::ShowValues()
{
    SettingsContext & settings = m_settings;
    Document()->SetClass("game-running", m_running);
    const uint32_t gpuFeatures = ResolvedGpuFeatures(m_settings.IsGame());
    const bool customEditable = CustomGpuBehaviorsEditable(m_settings);
    for (const GpuBehavior & behavior : kGpuBehaviors)
    {
        SetClass(Document(), behavior.id, "on", HasGpuFeature(gpuFeatures, behavior.feature));
        SetClass(Document(), behavior.id, "locked", !customEditable);
    }
    for (const Toggle & toggle : kToggles)
    {
        const bool inapplicable = Inapplicable(toggle, m_settings);
        const bool on = toggle.invert ? !Get(toggle, m_settings) : Get(toggle, m_settings);
        SetClass(Document(), toggle.id, "on", on && !inapplicable);
        SetClass(Document(), toggle.id, "locked", (m_running && !toggle.live) || inapplicable);
    }
    for (const List & list : kLists)
    {
        const int selected = std::string_view{list.setting} == NXVideoSetting::SystemAntiAliasing
            ? static_cast<int>(EffectiveProfileAntiAliasing(
                static_cast<ScalingFilter>(settings.GetInt(NXVideoSetting::SystemScalingFilter)),
                static_cast<RendererBackend>(settings.GetInt(NXVideoSetting::GraphicsAPI)),
                static_cast<AntiAliasing>(settings.GetInt(list.setting))))
            : ShownListValue(list, settings);
        Choose(Select(Document(), list.id), std::to_string(selected));
        SetDisabled(Document(), list.id, m_running && !list.live);
    }
    const int speed = std::clamp(settings.GetInt(NXOsSetting::SystemSpeedLimit), kSpeedMin, kSpeedMax);
    SetClass(Document(), "speed", "off", !settings.GetBool(NXOsSetting::UseSpeedLimit));
    SetRange(Document(), "speed-range", speed);
    SetText("speed-text", std::to_string(speed) + "%");
    SetDisabled(Document(), "audio-engine", m_running);
    SetDisabled(Document(), "audio-device", m_running);
    SetDisabled(Document(), "audio-input", m_running);

    ShowHotkeys();
    m_settings.Decorate(Document(), [this](const char * setting) { return CanChange(setting); });
    auto * filter = rmlui_dynamic_cast<Rml::ElementFormControlInput *>(Document()->GetElementById("log-filter"));
    if (filter != nullptr && filter->GetValue() != settings.GetString(NXCoreSetting::LogFilter))
    {
        filter->SetValue(settings.GetString(NXCoreSetting::LogFilter));
    }
}

void AdvancedDialog::ApplyChange(const std::string & id)
{
    SettingsContext & settings = m_settings;
    Rml::Element * element = Document()->GetElementById(id);
    std::string text;
    if (auto * select = rmlui_dynamic_cast<Rml::ElementFormControlSelect *>(element))
    {
        text = select->GetValue();
    }
    else if (auto * input = rmlui_dynamic_cast<Rml::ElementFormControlInput *>(element))
    {
        text = input->GetValue();
    }
    else
    {
        return;
    }
    if (m_settings.IsGame() && (id == "audio-device" || id == "audio-input" || id == "audio-engine" || id == "log-filter")) return;
    const int value = std::atoi(text.c_str());

    const char * setting = nullptr;
    if (id == "audio-device")
    {
        if (!m_running && text != settings.GetString(NXAudioSetting::OutputDeviceId))
        {
            settings.SetString(NXAudioSetting::OutputDeviceId, text.c_str());
            m_unsaved = true;
        }
        return;
    }
    if (id == "audio-input")
    {
        if (!m_running && text != settings.GetString(NXAudioSetting::InputDeviceId))
        {
            settings.SetString(NXAudioSetting::InputDeviceId, text.c_str());
            m_unsaved = true;
        }
        return;
    }
    if (id == "audio-engine")
    {
        if (!m_running && value != settings.GetInt(NXAudioSetting::SinkId))
        {
            settings.SetInt(NXAudioSetting::SinkId, value);
            m_unsaved = true;
            // The microphones are those of the engine.
            FillLists();
            m_changes.clear();
        }
        return;
    }
    if (id == "speed-range")
    {
        // The slider shows a limit out of its reach at its end: that is not
        // the user choosing the end.
        if (value == std::clamp(settings.GetInt(NXOsSetting::SystemSpeedLimit), kSpeedMin, kSpeedMax))
        {
            return;
        }
        setting = NXOsSetting::SystemSpeedLimit;
    }
    else
    {
        const auto list = std::find_if(std::begin(kLists), std::end(kLists), [&id](const List & candidate) { return id == candidate.id; });
        if (list == std::end(kLists) || (m_running && !list->live) || (list->interface && m_settings.IsGame()))
        {
            return;
        }
        if (list->interface)
        {
            if (settings.GetInt(list->setting) != value)
            {
                settings.SetInt(list->setting, value);
                SaveUISetting();
            }
            return;
        }
        setting = list->setting;
    }
    if (std::string_view{setting} == NXVideoSetting::SystemAntiAliasing) {
        const auto profile = static_cast<ScalingFilter>(settings.GetInt(NXVideoSetting::SystemScalingFilter));
        if (IsAutomaticScalingFilter(profile)) {
            const auto effective = EffectiveProfileAntiAliasing(profile,
                static_cast<RendererBackend>(settings.GetInt(NXVideoSetting::GraphicsAPI)),
                static_cast<AntiAliasing>(settings.GetInt(setting)));
            // Ignore change events generated when showing the effective preset.
            if (value == static_cast<int>(effective)) return;
            ActivateCustomPresentation(settings);
            settings.SetInt(setting, value);
            m_unsaved = true;
            ShowValues();
            return;
        }
    }
    if (settings.GetInt(setting) != value)
    {
        settings.SetInt(setting, value);
        m_unsaved = true;
        ShowValues();
    }
}

bool AdvancedDialog::CanChange(const char * setting) const
{
    if (IsDisabledDebugSetting(setting))
    {
        return false;
    }
    if (!m_running)
    {
        return true;
    }
    const std::string_view key(setting);
    for (const Toggle & toggle : kToggles)
    {
        if (key == toggle.setting)
        {
            return toggle.live;
        }
    }
    for (const List & list : kLists)
    {
        if (key == list.setting)
        {
            return list.live;
        }
    }
    return key == NXOsSetting::SystemSpeedLimit;
}

void AdvancedDialog::ApplyLogFilter()
{
    if (m_settings.IsGame()) return;
    SettingsContext & settings = m_settings;
    auto * filter = rmlui_dynamic_cast<Rml::ElementFormControlInput *>(Document()->GetElementById("log-filter"));
    if (filter == nullptr)
    {
        return;
    }
    // An empty filter writes nothing of use: the usual one takes its place.
    const std::string value = filter->GetValue().empty() ? settings.GetDefaultString(NXCoreSetting::LogFilter) : filter->GetValue();
    if (value != settings.GetString(NXCoreSetting::LogFilter))
    {
        settings.SetString(NXCoreSetting::LogFilter, value.c_str());
        SaveCoreSetting();
    }
    ShowValues();
}

void AdvancedDialog::RestoreDefaults()
{
    if (m_settings.IsGame())
    {
        m_settings.InheritAll([this](const char * setting) { return CanChange(setting); });
        m_unsaved = true;
        FillLists();
        m_changes.clear();
        ShowValues();
        return;
    }
    SettingsContext & settings = m_settings;
    // What a running game holds stays as it is.
    for (const Toggle & toggle : kToggles)
    {
        if ((toggle.live || !m_running) && !IsDisabledDebugSetting(toggle.setting) &&
            std::string_view(toggle.setting) != NXCoreSetting::DebugSettingsEnabled)
        {
            Set(toggle, settings.GetDefaultBool(toggle.setting), m_settings);
        }
    }
    for (const List & list : kLists)
    {
        if ((list.live || !m_running) && !IsDisabledDebugSetting(list.setting))
        {
            settings.SetInt(list.setting, settings.GetDefaultInt(list.setting));
        }
    }
    SaveUISetting();
    settings.SetInt(NXOsSetting::SystemSpeedLimit, settings.GetDefaultInt(NXOsSetting::SystemSpeedLimit));
    if (!IsDisabledDebugSetting(NXCoreSetting::LogFilter))
    {
        settings.SetString(NXCoreSetting::LogFilter, settings.GetDefaultString(NXCoreSetting::LogFilter));
    }
    if (SettingsStore::GetInstance().DebugSettingsEnabled())
    {
        ResetCustomGpuBehaviors(false);
    }
    Hotkeys::RestoreDefaults();
    m_hotkeyAsked = -1;
    m_hotkeyNote.clear();
    SaveCoreSetting();
    if (!m_running)
    {
        settings.SetInt(NXAudioSetting::SinkId, settings.GetDefaultInt(NXAudioSetting::SinkId));
        settings.SetString(NXAudioSetting::InputDeviceId, settings.GetDefaultString(NXAudioSetting::InputDeviceId));
        settings.SetString(NXAudioSetting::OutputDeviceId, settings.GetDefaultString(NXAudioSetting::OutputDeviceId));
    }
    m_unsaved = true;
    FillLists();
    m_changes.clear();
    ShowValues();
}
