#include "game_details_panel.h"
#include "rml_events.h"
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <nxemu/ui/i18n/translation.h>

namespace
{
std::string Encoded(const std::string & text)
{
    return Rml::StringUtilities::EncodeRml(text);
}

std::string SectionTitle(GameAddOn::Kind kind)
{
    switch (kind)
    {
    case GameAddOn::Kind::Update: return Tr("Updates");
    case GameAddOn::Kind::AddOnContent: return Tr("DLC");
    default: return Tr("Mods");
    }
}

size_t AddOnContentCount(const GameAddOn & addOn)
{
    return static_cast<size_t>(std::count(addOn.version.begin(), addOn.version.end(), ',')) + 1;
}
} // namespace

GameDetailsPanel::GameDetailsPanel(Rml::Element * panel, std::function<void(size_t)> onToggleAddOn) :
    m_panel(panel)
{
    UiEvents::Listen(m_panel->GetElementById("details-id"), "click", [this](Rml::Event & event) {
        if (m_titleId.empty() || !SDL_SetClipboardText(m_titleId.c_str()))
        {
            return;
        }
        constexpr uint64_t kCopiedMs = 1500;
        m_idCopiedUntil = SDL_GetTicks() + kCopiedMs;
        event.GetCurrentElement()->SetClass("copied", true);
    });
    UiEvents::Listen(m_panel->GetElementById("details-addons"), "click", [onToggleAddOn = std::move(onToggleAddOn)](Rml::Event & event) {
        Rml::Element * toggle = UiEvents::ClosestWithClass(event.GetTargetElement(), "switch");
        toggle = toggle != nullptr ? toggle : UiEvents::ClosestWithClass(event.GetTargetElement(), "update-chip");
        const int index = toggle != nullptr && !toggle->IsClassSet("locked") ? toggle->GetAttribute<int>("data-addon", -1) : -1;
        if (index >= 0)
        {
            onToggleAddOn(static_cast<size_t>(index));
        }
    });
}

void GameDetailsPanel::Clear()
{
    m_panel->SetClass("has-game", false);
    if (!m_bannerSource.empty())
    {
        if (Rml::Element * banner = m_panel->GetElementById("details-banner"))
        {
            banner->RemoveProperty("decorator");
        }
        Rml::ReleaseTexture("nxblur:" + m_bannerSource);
        m_bannerSource.clear();
        m_panel->SetClass("has-banner", false);
    }
}

void GameDetailsPanel::Update()
{
    if (m_idCopiedUntil == 0 || SDL_GetTicks() < m_idCopiedUntil)
    {
        return;
    }
    m_idCopiedUntil = 0;
    if (Rml::Element * id = m_panel->GetElementById("details-id"))
    {
        id->SetClass("copied", false);
    }
}

void GameDetailsPanel::ShowGame(const std::string & title, const std::string & iconSource, const GameHeader & header)
{
    m_panel->SetClass("has-game", true);
    SetRml("details-title", Encoded(title));
    if (Rml::Element * titleElement = m_panel->GetElementById("details-title"))
    {
        titleElement->SetAttribute("title", title); // one line in the header, the whole title on hover
    }
    if (Rml::Element * icon = m_panel->GetElementById("details-icon"))
    {
        if (iconSource.empty())
        {
            icon->RemoveAttribute("src");
        }
        else if (icon->GetAttribute<Rml::String>("src", "") != iconSource)
        {
            icon->SetAttribute("src", iconSource);
        }
        icon->SetClass("shown", !iconSource.empty());
    }
    // The header's banner: the same picture, zoomed to cover the header, blurred and veiled from the left
    if (Rml::Element * banner = m_panel->GetElementById("details-banner"); banner != nullptr && iconSource != m_bannerSource)
    {
        const std::string previous = std::move(m_bannerSource);
        m_bannerSource = iconSource;
        if (iconSource.empty())
        {
            banner->RemoveProperty("decorator");
        }
        else
        {
            banner->SetProperty("decorator", "image(nxblur:" + iconSource + " cover center center)"); // blurred at load (UiRenderer)
        }
        if (!previous.empty())
        {
            Rml::ReleaseTexture("nxblur:" + previous);
        }
        m_panel->SetClass("has-banner", !iconSource.empty());
    }
    SetRml("details-publisher", Encoded(header.publisher));
    std::string rml;
    for (const auto & [text, hint] : header.badges)
    {
        if (!text.empty())
        {
            rml += "<div class=\"details-badge\" title=\"" + Encoded(hint) + "\">" + Encoded(text) + "</div>";
        }
    }
    SetRml("details-badges", rml);
    if (Rml::Element * id = m_panel->GetElementById("details-id"))
    {
        if (m_titleId != header.titleId)
        {
            m_titleId = header.titleId;
            m_idCopiedUntil = 0;
            id->SetClass("copied", false);
        }
        id->SetClass("shown", !m_titleId.empty());
        // Copied: the check takes the place of "ID", so the chip keeps its width
        SetRml("details-id", "<div class=\"id-label\">ID</div><img class=\"id-check\" src=\"images/check.png\"/><div class=\"id-value\">" +
                                 Encoded(m_titleId) + "</div>");
    }
}

void GameDetailsPanel::ShowDetails(const GameDetails * details, bool locked, bool canConfigure)
{
    const bool known = details != nullptr;
    SetLocked("details-configure", !known || !canConfigure, known ? Tr("Only the running game can be configured") : Tr("Reading game information"), Tr("Settings for this game only"));
    SetLocked("details-folders", !known, {}, Tr("Open game and shader profile folders"));
    if (!known)
    {
        SetRml("details-addons", {});
        return;
    }

    const std::string switchLock = locked ? " locked\" title=\"" + Encoded(Tr("Add-ons cannot change while a game is running")) : std::string();
    auto chip = [locked](const GameAddOn & addOn, size_t index, const std::string & text) {
        const std::string hint = locked ? Tr("Add-ons cannot change while a game is running") : addOn.enabled ? Tr("On: click to turn it off") : Tr("Off: click to turn it on");
        return "<div class=\"update-chip" + std::string(addOn.enabled ? " on" : "") + (locked ? " locked" : "") + "\" title=\"" + Encoded(hint) +
               "\" data-addon=\"" + std::to_string(index) + "\">" + Encoded(text) + "</div>";
    };
    // Updates and DLC share one line: each title with its chips, a chip per version or per add-on content entry
    std::string updates, dlc;
    for (size_t i = 0; i < details->addOns.size(); i++)
    {
        const GameAddOn & addOn = details->addOns[i];
        if (addOn.kind == GameAddOn::Kind::Update)
        {
            updates += chip(addOn, i, addOn.version.empty() ? addOn.name : addOn.version);
        }
        else if (addOn.kind == GameAddOn::Kind::AddOnContent)
        {
            dlc += chip(addOn, i, TrCount("%n item", "%n items", AddOnContentCount(addOn)));
        }
    }
    std::string line;
    if (!updates.empty())
    {
        line += "<div class=\"details-section-title\">" + Encoded(SectionTitle(GameAddOn::Kind::Update)) + "</div><div class=\"update-chips\">" + updates + "</div>";
    }
    if (!dlc.empty())
    {
        line += "<div class=\"details-section-title" + std::string(line.empty() ? "" : " next") + "\">" + Encoded(SectionTitle(GameAddOn::Kind::AddOnContent)) +
                "</div><div class=\"update-chips\">" + dlc + "</div>";
    }
    std::string rml;
    if (!line.empty())
    {
        rml += "<div class=\"details-section updates\">" + line + "</div>";
    }

    std::string rows;
    size_t count = 0;
    for (size_t i = 0; i < details->addOns.size(); i++)
    {
        const GameAddOn & addOn = details->addOns[i];
        if (addOn.kind != GameAddOn::Kind::Mod)
        {
            continue;
        }
        count++;
        rows += "<div class=\"addon-row\"><div class=\"addon-name\">" + Encoded(addOn.name) + "</div><div class=\"addon-version\">" + Encoded(addOn.version) +
                "</div><div class=\"switch" + (addOn.enabled ? " on" : "") + switchLock + "\" data-addon=\"" + std::to_string(i) +
                "\"><div class=\"switch-knob\"/></div></div>";
    }
    if (!rows.empty())
    {
        rml += "<div class=\"details-section\"><div class=\"details-section-title\">" + Encoded(SectionTitle(GameAddOn::Kind::Mod)) + " (" + std::to_string(count) +
               ")</div><div class=\"details-section-line\"/></div>" + rows;
    }
    if (rml.empty())
    {
        rml = "<div class=\"details-note\">" + Encoded(Tr("No update, DLC or mod found for this game.")) + "</div>";
    }
    SetRml("details-addons", rml);
}

void GameDetailsPanel::SetRml(const char * id, const std::string & rml)
{
    Rml::Element * element = m_panel->GetElementById(id);
    if (element != nullptr && element->GetInnerRML() != rml)
    {
        element->SetInnerRML(rml);
    }
}

void GameDetailsPanel::SetLocked(const char * id, bool locked, const std::string & lockedHint, const std::string & hint)
{
    if (Rml::Element * element = m_panel->GetElementById(id))
    {
        element->SetClass("locked", locked);
        const std::string & title = locked ? lockedHint : hint;
        if (element->GetAttribute<Rml::String>("title", "") != title)
        {
            element->SetAttribute("title", title);
        }
    }
}
