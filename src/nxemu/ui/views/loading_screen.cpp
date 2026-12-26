#include "loading_screen.h"
#include "load_stage.h"
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>
#include <algorithm>
#include <optional>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu/ui/host/ui_renderer.h>
#include <nxemu/ui/i18n/translation.h>
#include <nxemu/ui/library/rom_properties.h>

namespace
{
constexpr int kIndeterminate = -1;
constexpr const char * kUnnamed = TrMark("Loading");
constexpr const char * kOpening = TrMark("Opening the game...");
// The game starts with the shaders it uses first, in the order it first used them: the button
// comes once that many are ready (a quarter of a smaller cache), so the start does not stutter.
constexpr int kContinueAfter = 512;
// Shaders compiled before reload in a second or two: the button only comes for a build that takes longer.
// After a look at its pace, the build's whole time is projected; a long one shows the button then, grey
// until the first shaders are ready. The first shaders alone are slow: a shorter look takes a reload for a build.
constexpr std::chrono::seconds kPaceLook = std::chrono::seconds(2);
constexpr auto kOfferFrom = std::chrono::seconds(5);
} // namespace

LoadingScreen::LoadingScreen(Rml::Element * panel, UiRenderer & renderer) :
    m_panel(panel),
    m_renderer(renderer)
{
}

LoadingScreen::~LoadingScreen()
{
    Reset();
}

void LoadingScreen::Reset()
{
    for (const char * id : {"loading-logo", "loading-icon", "loading-banner"})
    {
        if (Rml::Element * image = m_panel->GetElementById(id))
        {
            image->RemoveAttribute("src");
            image->SetClass("shown", false);
        }
    }
    for (const std::string & source : m_images)
    {
        m_renderer.RemoveMemoryImage(source);
    }
    m_images.clear();
    m_title.clear();
    m_hasGame = false;
    m_canContinue = false;
    m_continueRequested = false;
    m_buildStart.reset();
    m_offerContinue = false;
    m_timeEstimate.Reset();
    SetText("loading-hint", "");
    SetText("loading-eta", "");
}

void LoadingScreen::Announce(const std::string & title, const std::string & iconSource, std::vector<uint8_t> cachedIcon)
{
    Reset();
    m_title = title;
    m_announcedTick = SettingsStore::GetInstance().GetInt(NXCoreSetting::DiskCacheLoadTick);
    if (iconSource.empty())
    {
        SetImage("loading-icon", std::move(cachedIcon));
    }
    else if (Rml::Element * image = m_panel->GetElementById("loading-icon"))
    {
        image->SetAttribute("src", iconSource);
        image->SetClass("shown", true);
    }
    SetText("loading-title", m_title.empty() ? Tr(kUnnamed) : m_title);
    SetStatus(Tr(kOpening));
    SetProgress(kIndeterminate);
}

bool LoadingScreen::KeepLibraryIcon(const std::string & iconSource)
{
    const Rml::Element * icon = m_panel->GetElementById("loading-icon");
    if (icon == nullptr || icon->GetAttribute<Rml::String>("src", "") != iconSource)
    {
        return false;
    }
    // The scan replaced its copy of the artwork. Release this one when the loading screen resets.
    m_images.push_back(iconSource);
    return true;
}

void LoadingScreen::SetGame(IRomInfo & info)
{
    if (m_title.empty())
    {
        m_title = RomProperties::Title(info);
        SetText("loading-title", m_title.empty() ? Tr(kUnnamed) : m_title);
    }
    SetImage("loading-logo", RomProperties::Logo(info));
    if (Rml::Element * icon = m_panel->GetElementById("loading-icon"); icon != nullptr && !icon->IsClassSet("shown"))
    {
        SetImage("loading-icon", RomProperties::Icon(info));
    }
    SetImage("loading-banner", RomProperties::Banner(info));
    m_hasGame = true;
}

void LoadingScreen::Update()
{
    SetText("loading-title", m_title.empty() ? Tr(kUnnamed) : m_title);
    SettingsStore & settings = SettingsStore::GetInstance();
    const bool reported = settings.GetInt(NXCoreSetting::DiskCacheLoadTick) != m_announcedTick;
    const LoadStage stage = reported ? static_cast<LoadStage>(settings.GetInt(NXCoreSetting::DiskCacheLoadStage)) : LoadStage::Game;
    const int current = settings.GetInt(NXCoreSetting::DiskCacheLoadCurrent);
    const int total = settings.GetInt(NXCoreSetting::DiskCacheLoadTotal);
    const bool compiling = (stage == LoadStage::Shaders || stage == LoadStage::BuildProfile || stage == LoadStage::BuildGame) && total > 0 && current < total;
    SetText("loading-hint", settings.GetBool(NXCoreSetting::ShaderRecordingOff) ? Tr("Shaders are not recorded while mods or cheats are active.") : "");
    std::string remaining;
    std::optional<long long> secondsLeft;
    if (compiling)
    {
        const auto estimate = m_timeEstimate.Update(static_cast<int>(stage), current, total);
        if (estimate)
        {
            secondsLeft = estimate->count();
            const auto seconds = *secondsLeft;
            if (seconds < 60)
                remaining = Tr("About %1 s remaining", {std::to_string(5 * ((seconds + 4) / 5))});
            else
                remaining = Tr("About %1 min remaining", {std::to_string((seconds + 59) / 60)});
        }
        else
            remaining = Tr("Estimating time remaining...");
    }
    else m_timeEstimate.Reset();
    SetText("loading-eta", remaining.empty() ? remaining : "·  " + remaining);
    // The button sends the rest of a long shader build to the background. Shaders already compiled reload
    // in a second or two: then it never shows. Once offered it stays until the build ends.
    const bool building = compiling;
    if (!building)
    {
        m_buildStart.reset();
        m_offerContinue = false;
    }
    else if (!m_buildStart)
    {
        m_buildStart = std::chrono::steady_clock::now();
        m_buildStartCount = current;
    }
    else if (!m_offerContinue)
    {
        const auto elapsed = std::chrono::steady_clock::now() - *m_buildStart;
        const int built = current - m_buildStartCount;
        if (elapsed >= kOfferFrom)
        {
            m_offerContinue = true;
        }
        else if (elapsed >= kPaceLook && built > 0 && total > m_buildStartCount)
        {
            const double completed = static_cast<double>(built) / (total - m_buildStartCount);
            m_offerContinue = elapsed >= kOfferFrom * completed;
        }
    }
    const int continueAfter = std::clamp(total / 4, 1, kContinueAfter);
    m_canContinue = building && m_offerContinue && current >= continueAfter;
    if (Rml::Element * button = m_panel->GetElementById("loading-continue"))
    {
        button->SetClass("enabled", m_canContinue && !m_continueRequested);
    }
    // Out of sight the button keeps its place, so the box does not move
    if (Rml::Element * actions = m_panel->QuerySelector(".loading-actions"))
    {
        actions->SetClass("shown", m_continueRequested || (building && m_offerContinue));
    }
    std::string action = Tr("Play now, finish in the background");
    if (m_continueRequested)
        action = Tr("Starting the game...");
    else if (building && current < continueAfter)
    {
        // The time to the button, at the pace of the whole estimate.
        if (secondsLeft && total > current)
        {
            const long long seconds = std::max(1LL, *secondsLeft * (continueAfter - current) / (total - current));
            action = seconds < 60 ? Tr("Wait %1 s to play now", {std::to_string(5 * ((seconds + 4) / 5))})
                                  : Tr("Wait %1 min to play now", {std::to_string((seconds + 59) / 60)});
        }
        else
            action = Tr("Preparing the first shaders...");
    }
    SetText("loading-continue", action);
    if (stage == LoadStage::Shaders || stage == LoadStage::ReadProfile || stage == LoadStage::ImportProfile ||
        stage == LoadStage::BuildProfile || stage == LoadStage::SearchGame || stage == LoadStage::BuildGame)
    {
        const char* label = stage == LoadStage::ReadProfile ? TrMark("Reading and verifying shaders") :
                            stage == LoadStage::ImportProfile ? TrMark("Importing shaders") :
                            stage == LoadStage::BuildProfile ? TrMark("Compiling imported shaders") :
                            stage == LoadStage::SearchGame ? TrMark("Looking for shaders in the game") :
                            stage == LoadStage::BuildGame ? TrMark("Compiling the game's shaders") : TrMark("Preparing shaders");
        const int shown = std::clamp(current, 0, std::max(total, 0));
        const int percent = total > 0 ? static_cast<int>(100.0 * shown / total) : kIndeterminate;
        // The search counts the bytes of the game, not shaders
        SetStatus(Tr(label), total <= 0 ? "" : stage == LoadStage::SearchGame ? std::to_string(percent) + " %" : std::to_string(shown) + " / " + std::to_string(total));
        SetProgress(percent);
    }
    else if (stage == LoadStage::Launch)
    {
        SetStatus(Tr("Starting..."));
        SetProgress(100);
    }
    else
    {
        SetStatus(Tr(kOpening));
        SetProgress(kIndeterminate);
    }
}

bool LoadingScreen::RequestContinue()
{
    if (!m_canContinue || m_continueRequested)
    {
        return false;
    }
    m_continueRequested = true;
    Update();
    return true;
}

void LoadingScreen::SetImage(const char * id, std::vector<uint8_t> encoded)
{
    Rml::Element * image = m_panel->GetElementById(id);
    if (image == nullptr || encoded.empty())
    {
        return;
    }
    m_images.push_back(m_renderer.AddMemoryImage(std::move(encoded)));
    image->SetAttribute("src", m_images.back());
    image->SetClass("shown", true);
}

void LoadingScreen::SetText(const char * id, const std::string & text)
{
    Rml::Element * element = m_panel->GetElementById(id);
    const Rml::String rml = Rml::StringUtilities::EncodeRml(text);
    if (element != nullptr && element->GetInnerRML() != rml)
    {
        element->SetInnerRML(rml);
    }
}

void LoadingScreen::SetStatus(const std::string & text, const std::string & count)
{
    SetText("loading-text", text);
    SetText("loading-count", count);
}

void LoadingScreen::SetProgress(int percent)
{
    Rml::Element * fill = m_panel->GetElementById("loading-fill");
    if (fill == nullptr)
    {
        return;
    }
    const bool indeterminate = percent == kIndeterminate;
    fill->SetClass("indeterminate", indeterminate);
    if (indeterminate)
    {
        fill->RemoveProperty(Rml::PropertyId::Width);
    }
    else
    {
        fill->SetProperty(Rml::PropertyId::Width, Rml::Property(static_cast<float>(std::clamp(percent, 0, 100)), Rml::Unit::PERCENT));
    }
}
