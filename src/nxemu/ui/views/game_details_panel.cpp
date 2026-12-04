#include "game_details_panel.h"
#include "rml_events.h"
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <cctype>
#include <common/shell_open.h>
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

std::string CategoryLabel(const std::string & category)
{
    if (category == "patch") return Tr("Patch");
    if (category == "cheat") return Tr("Cheat");
    if (category == "translation") return Tr("Translation");
    return Tr("Mod");
}

// A parameter's name as shown: short ones (fps, lod) in capitals, others with a capital first letter
std::string ParamLabel(const std::string & name)
{
    std::string label = name;
    for (char & c : label)
    {
        c = c == '_' ? ' ' : c;
    }
    if (label.size() <= 3)
    {
        std::transform(label.begin(), label.end(), label.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    }
    else if (!label.empty())
    {
        label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
    }
    return label;
}

// Up to this many values show as buttons, more in a list
constexpr size_t MaxParamButtons = 6;

// Fewer mods that are off than this are listed without being opened

// From this many mods on, a field searches them
constexpr size_t SearchShownFrom = 10;

std::string Lowered(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// The filter a category falls under: translations go with the mods
std::string FilterKind(const std::string & category)
{
    return category == "patch" || category == "cheat" ? category : "mod";
}

// The attributes the filter reads on a row; incompatible: made for other versions of the game
std::string FilterData(const std::string & category, const std::string & name, bool incompatible)
{
    return " data-kind=\"" + FilterKind(category) + "\" data-name=\"" + Encoded(Lowered(name)) + "\"" + (incompatible ? " data-incompatible=\"1\"" : "");
}

// The end of a row's first line: a mark when it is made for other versions, its kind, and an "i" whose bubble holds the
// rest (one line each); with a homepage, a click on the "i" opens it
std::string RowTail(const std::string & category, bool incompatible, const std::string & madeFor, std::vector<std::string> info, const std::string & homepage)
{
    std::string rml;
    if (incompatible)
    {
        // A red error mark; its bubble says which versions of the game the entry is made for
        rml += "<div class=\"mod-flag\" title=\"" + Encoded(Tr("Not made for your version of the game") + (madeFor.empty() ? "" : "\n" + madeFor)) + "\">!</div>";
    }
    rml += "<div class=\"mod-badge " + Encoded(category) + "\">" + Encoded(CategoryLabel(category)) + "</div>";
    if (!homepage.empty())
    {
        info.push_back(Tr("Click: open the homepage"));
    }
    std::string text;
    for (const std::string & line : info)
    {
        if (!line.empty())
        {
            text += (text.empty() ? "" : "\n") + line;
        }
    }
    if (!text.empty())
    {
        rml += "<div class=\"mod-info" + std::string(homepage.empty() ? "" : " nxdb-link\" data-url=\"" + Encoded(homepage)) + "\" title=\"" + Encoded(text) +
               "\">i</div>";
    }
    return rml;
}
} // namespace

GameDetailsPanel::GameDetailsPanel(Rml::Element * panel, std::function<void(size_t)> onToggleAddOn, SetParamCallback onSetParam,
                                   std::function<void(size_t)> onNxdbInstall) :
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
    // The main page and the mods page hold the same rows: one handler for both
    auto click = [this, onToggleAddOn = std::move(onToggleAddOn), onSetParam, onNxdbInstall = std::move(onNxdbInstall)](Rml::Event & event) {
        Rml::Element * target = event.GetTargetElement();
        if (UiEvents::ClosestWithClass(target, "all-mods") != nullptr)
        {
            ShowModsPage(true);
            return;
        }
        if (UiEvents::ClosestWithClass(target, "mods-page-back") != nullptr)
        {
            ShowModsPage(false);
            return;
        }
        if (UiEvents::ClosestWithClass(target, "compat-chip") != nullptr)
        {
            m_compatOnly = !m_compatOnly;
            ApplyFilter();
            return;
        }
        if (Rml::Element * chip = UiEvents::ClosestWithClass(target, "kind-chip"); chip != nullptr)
        {
            m_kindFilter = chip->GetAttribute<Rml::String>("data-kind", "");
            ApplyFilter();
            return;
        }
        if (Rml::Element * button = UiEvents::ClosestWithClass(target, "nxdb-install"); button != nullptr)
        {
            const int index = !button->IsClassSet("locked") ? button->GetAttribute<int>("data-nxdb", -1) : -1;
            if (index >= 0)
            {
                onNxdbInstall(static_cast<size_t>(index));
            }
            return;
        }
        if (Rml::Element * link = UiEvents::ClosestWithClass(target, "nxdb-link"); link != nullptr)
        {
            const Rml::String url = link->GetAttribute<Rml::String>("data-url", "");
            if (url.rfind("https://", 0) == 0)
            {
                ShellOpen(url.c_str());
            }
            return;
        }
        if (Rml::Element * group = UiEvents::ClosestWithClass(target, "mod-group"); group != nullptr && group->IsClassSet("collapsible"))
        {
            // Only the class changes: the rows stay as they are while this event runs
            m_fixesOpen = !m_fixesOpen;
            group->SetClass("open", m_fixesOpen);
            return;
        }
        if (Rml::Element * choice = UiEvents::ClosestWithClass(target, "param-choice"); choice != nullptr)
        {
            const int index = !choice->IsClassSet("locked") && !choice->IsClassSet("selected") ? choice->GetAttribute<int>("data-addon", -1) : -1;
            if (index >= 0)
            {
                onSetParam(static_cast<size_t>(index), choice->GetAttribute<Rml::String>("data-param", ""), choice->GetAttribute<Rml::String>("data-value", ""));
            }
            return;
        }
        Rml::Element * toggle = UiEvents::ClosestWithClass(target, "switch");
        toggle = toggle != nullptr ? toggle : UiEvents::ClosestWithClass(target, "update-chip");
        const int index = toggle != nullptr && !toggle->IsClassSet("locked") ? toggle->GetAttribute<int>("data-addon", -1) : -1;
        if (index >= 0)
        {
            onToggleAddOn(static_cast<size_t>(index));
        }
    };
    auto change = [this, onSetParam](Rml::Event & event) {
        Rml::Element * select = event.GetTargetElement();
        if (select != nullptr && select->IsClassSet("mods-search"))
        {
            m_search = Lowered(event.GetParameter<Rml::String>("value", ""));
            ApplyFilter();
            return;
        }
        if (select == nullptr || !select->IsClassSet("param-select"))
        {
            return;
        }
        const int index = select->GetAttribute<int>("data-addon", -1);
        const Rml::String value = event.GetParameter<Rml::String>("value", "");
        if (index >= 0 && !value.empty())
        {
            onSetParam(static_cast<size_t>(index), select->GetAttribute<Rml::String>("data-param", ""), value);
        }
    };
    for (const char * id : {"details-addons", "details-mods-page"})
    {
        Rml::Element * page = m_panel->GetElementById(id);
        UiEvents::Listen(page, "click", click);
        UiEvents::Listen(page, "change", change);
    }
}

void GameDetailsPanel::ShowModsPage(bool shown)
{
    if (shown == m_modsPage)
    {
        return;
    }
    // The main page comes back where it was left; the mods page always opens at its top
    if (shown)
    {
        m_mainScrollTop = m_panel->GetScrollTop();
    }
    m_modsPage = shown;
    m_panel->SetClass("back", !shown);
    m_panel->SetClass("mods-page", shown);
    m_panel->SetScrollTop(shown ? 0.0f : m_mainScrollTop);
}

std::string GameDetailsPanel::ModRow(const GameAddOn & addOn, size_t index, bool locked, const NxdbRow * update, size_t updateIndex) const
{
    const std::string data = " data-addon=\"" + std::to_string(index) + "\"";
    const std::string lockHint = Encoded(Tr("Add-ons cannot change while a game is running"));
    const bool incompatible = !addOn.versionWarning.empty();
    std::string rml = "<div class=\"mod-row" + std::string(addOn.enabled ? " on" : "") + (incompatible ? " incompatible" : "") + "\"" + FilterData(addOn.category, addOn.name, incompatible) +
                      "><div class=\"switch" + (addOn.enabled ? " on" : "") + (locked ? " locked\" title=\"" + lockHint : std::string()) + "\"" + data +
                      "><div class=\"switch-knob\"/></div>";
    std::string versions;
    for (const std::string & version : addOn.versions)
    {
        versions += (versions.empty() ? "" : ", ") + version;
    }
    const std::string madeFor = incompatible ? addOn.versionWarning : versions.empty() ? std::string() : Tr("Made for your version") + " (" + versions + ")";
    rml += "<div class=\"mod-main\"><div class=\"mod-line\"><div class=\"addon-name\">" + Encoded(addOn.name) + "</div>" +
           RowTail(addOn.category, incompatible, addOn.versionWarning, {addOn.version, madeFor}, {}) + "</div>";
    if (update != nullptr && !update->error.empty())
    {
        rml += "<div class=\"nxdb-error\">" + Encoded(update->error) + "</div>";
    }
    if (addOn.enabled)
    {
        for (const GameAddOnParam & param : addOn.params)
        {
            // A live parameter changes the running game at once; the others wait for the next start
            const bool paramLocked = locked && !param.live;
            const std::string paramData = data + " data-param=\"" + Encoded(param.name) + "\"";
            const std::string name = (param.label.empty() ? ParamLabel(param.name) : param.label) + (param.unit.empty() ? "" : " (" + param.unit + ")");
            rml += "<div class=\"mod-param\"><div class=\"mod-param-name\">" + Encoded(name) + "</div>";
            if (param.values.size() <= MaxParamButtons)
            {
                rml += "<div class=\"segments mod-segments" + std::string(paramLocked ? " locked\" title=\"" + lockHint : std::string()) + "\">";
                for (const std::string & value : param.values)
                {
                    rml += "<div class=\"segment param-choice" + std::string(value == param.value ? " selected" : "") + (paramLocked ? " locked" : "") + "\"" +
                           paramData + " data-value=\"" + Encoded(value) + "\"><div>" + Encoded(value) + "</div></div>";
                }
                rml += "</div>";
            }
            else
            {
                rml += "<select class=\"param-select\"" + paramData + (paramLocked ? " disabled" : "") + ">";
                for (const std::string & value : param.values)
                {
                    rml += "<option value=\"" + Encoded(value) + "\"" + (value == param.value ? " selected" : "") + ">" + Encoded(value) + "</option>";
                }
                rml += "</select>";
            }
            rml += "</div>";
        }
    }
    // NXDB has a newer copy of this mod: updated from its own row
    return rml + "</div>" + (update != nullptr ? NxdbAction(*update, updateIndex, locked) : std::string()) + "</div>";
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
    SetRml("mods-page-game", Encoded(title));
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

std::string GameDetailsPanel::NxdbRowRml(const NxdbRow & row, size_t i, bool locked) const
{
    const bool incompatible = !row.versions.empty() && !row.compatible;
    const std::string madeFor = row.versions.empty() ? Tr("Game version not stated by the author")
                                : row.compatible     ? Tr("Made for your version") + " (" + row.versions + ")"
                                                     : Tr("Made for") + " " + row.versions;
    std::string rml = "<div class=\"nxdb-row" + std::string(row.highlight ? " highlight" : "") + (incompatible ? " incompatible" : "") + "\"" + FilterData(row.category, row.name, incompatible) +
                      "><div class=\"mod-main\"><div class=\"mod-line\"><div class=\"addon-name\">" + Encoded(row.name) + "</div>";
    if (!row.languages.empty())
    {
        rml += "<div class=\"mod-badge lang\">" + Encoded(row.languages) + "</div>";
    }
    rml += RowTail(row.category, incompatible, madeFor, {row.description, madeFor, row.facts}, row.homepage) + "</div>";
    if (!row.description.empty())
    {
        rml += "<div class=\"mod-short\">" + Encoded(row.description) + "</div>";
    }
    if (!row.error.empty())
    {
        rml += "<div class=\"nxdb-error\">" + Encoded(row.error) + "</div>";
    }
    return rml + "</div>" + NxdbAction(row, i, locked) + "</div>";
}

std::string GameDetailsPanel::NxdbAction(const NxdbRow & row, size_t i, bool locked) const
{
    std::string rml;
    switch (row.action)
    {
    case NxdbRow::Action::Installed:
        rml += "<div class=\"nxdb-state\">" + Encoded(Tr("Installed")) + "</div>";
        break;
    case NxdbRow::Action::Installing:
        rml += "<div class=\"nxdb-state\">" + (row.percent >= 0 ? std::to_string(row.percent) + " %" : Encoded(Tr("Installing"))) + "</div>";
        break;
    case NxdbRow::Action::Blocked:
        rml += "<div class=\"nxdb-state\" title=\"" + Encoded(Tr("A mod folder with this name exists: remove it to install this one")) + "\">" +
               Encoded(Tr("Name taken")) + "</div>";
        break;
    default:
        rml += "<div class=\"nxdb-install" +
               std::string(locked ? " locked\" title=\"" + Encoded(Tr("Add-ons cannot change while a game is running")) : std::string()) +
               "\" data-nxdb=\"" + std::to_string(i) + "\">" + Encoded(row.action == NxdbRow::Action::Update ? Tr("Update") : Tr("Install")) + "</div>";
        break;
    }
    return rml;
}

void GameDetailsPanel::ApplyFilter()
{
    Rml::Element * addons = m_panel->GetElementById("details-mods-list");
    if (addons == nullptr)
    {
        return;
    }
    addons->SetClass("filtering", !m_kindFilter.empty() || !m_search.empty() || m_compatOnly);
    Rml::ElementList elements;
    addons->GetElementsByClassName(elements, "kind-chip");
    for (Rml::Element * chip : elements)
    {
        chip->SetClass("selected", chip->GetAttribute<Rml::String>("data-kind", "") == m_kindFilter);
    }
    elements.clear();
    addons->GetElementsByClassName(elements, "compat-chip");
    for (Rml::Element * chip : elements)
    {
        chip->SetClass("selected", m_compatOnly);
    }
    // Each group counts the rows left shown, and goes away with none
    elements.clear();
    addons->GetElementsByClassName(elements, "mod-group");
    for (Rml::Element * group : elements)
    {
        Rml::Element * items = group->GetNextSibling();
        if (items == nullptr || !items->IsClassSet("mod-group-items"))
        {
            continue;
        }
        int shown = 0;
        for (int index = 0; index < items->GetNumChildren(); index++)
        {
            Rml::Element * row = items->GetChild(index);
            const bool kind = m_kindFilter.empty() || row->GetAttribute<Rml::String>("data-kind", "") == m_kindFilter;
            const bool text = m_search.empty() || row->GetAttribute<Rml::String>("data-name", "").find(m_search) != Rml::String::npos;
            const bool compat = !m_compatOnly || !row->HasAttribute("data-incompatible");
            row->SetClass("filtered", !(kind && text && compat));
            shown += kind && text && compat ? 1 : 0;
        }
        group->SetClass("empty", shown == 0);
        Rml::ElementList counts;
        group->GetElementsByClassName(counts, "mod-group-count");
        if (!counts.empty())
        {
            counts.front()->SetInnerRML(std::to_string(shown));
        }
    }
}

void GameDetailsPanel::ShowDetails(const GameDetails * details, bool locked, bool canConfigure, const NxdbView & nxdb)
{
    m_details = details;
    m_locked = locked;
    m_canConfigure = canConfigure;
    const bool known = details != nullptr;
    SetLocked("details-configure", !known || !canConfigure, known ? Tr("Only the running game can be configured") : Tr("Reading game information"), Tr("Settings for this game only"));
    SetLocked("details-folders", !known, {}, Tr("Open game and shader profile folders"));
    if (!known)
    {
        m_addonsRml.clear();
        m_pageRml.clear();
        SetRml("details-addons", {});
        SetRml("details-mods-list", {});
        ShowModsPage(false);
        SetRml("details-extra-badges", {});
        return;
    }
    // A downloaded shader pack shows as a badge under the header's badges; the hint says which version it was made for
    SetRml("details-extra-badges", nxdb.shaderPack.empty() ? std::string()
                                                           : "<div class=\"details-badge shader\" title=\"" + Encoded(nxdb.shaderPack) + "\">NXShader</div>");

    const bool sameGame = details->path == m_shownPath;
    if (!sameGame)
    {
        m_shownPath = details->path;
        ShowModsPage(false);
        m_fixesOpen = false;
        m_kindFilter.clear();
        m_search.clear();
        m_compatOnly = false;
        m_panel->SetScrollTop(0.0f);
    }
    std::string rml;
    std::string chips;
    for (size_t i = 0; i < details->addOns.size(); i++)
    {
        const GameAddOn & addOn = details->addOns[i];
        if (addOn.kind == GameAddOn::Kind::Update)
        {
            const std::string hint = locked ? Tr("Add-ons cannot change while a game is running") : addOn.enabled ? Tr("On: click to turn it off") : Tr("Off: click to turn it on");
            chips += "<div class=\"update-chip" + std::string(addOn.enabled ? " on" : "") + (locked ? " locked" : "") + "\" title=\"" + Encoded(hint) +
                     "\" data-addon=\"" + std::to_string(i) + "\">" + Encoded(addOn.version.empty() ? addOn.name : addOn.version) + "</div>";
        }
    }
    // Updates and DLC share one line: each title with its chips, a chip per version or per add-on content entry
    std::string line;
    if (!chips.empty())
    {
        line += "<div class=\"details-section-title\">" + Encoded(SectionTitle(GameAddOn::Kind::Update)) + "</div><div class=\"update-chips\">" + chips + "</div>";
    }
    chips.clear();
    for (size_t i = 0; i < details->addOns.size(); i++)
    {
        const GameAddOn & addOn = details->addOns[i];
        if (addOn.kind != GameAddOn::Kind::AddOnContent)
        {
            continue;
        }
        const size_t pieces = AddOnContentCount(addOn);
        const std::string hint = locked ? Tr("Add-ons cannot change while a game is running") : addOn.enabled ? Tr("On: click to turn it off") : Tr("Off: click to turn it on");
        chips += "<div class=\"update-chip" + std::string(addOn.enabled ? " on" : "") + (locked ? " locked" : "") + "\" title=\"" + Encoded(hint) + "\" data-addon=\"" +
                 std::to_string(i) + "\">" + Encoded(TrCount("%n item", "%n items", pieces)) + "</div>";
    }
    if (!chips.empty())
    {
        line += "<div class=\"details-section-title" + std::string(line.empty() ? "" : " next") + "\">" + Encoded(SectionTitle(GameAddOn::Kind::AddOnContent)) +
                "</div><div class=\"update-chips\">" + chips + "</div>";
    }
    if (!line.empty())
    {
        rml += "<div class=\"details-section updates\">" + line + "</div>";
    }

    // Mods, patches and cheats. The main page lists those that are on, then a button to the mods page; the mods page
    // lists them all: those that are on, those that are off with the catalog's entries not installed yet, then the
    // fixes, folded away (NXEmu installs them by itself from NXDB and they need no choice).
    // A catalog entry with a newer copy of an installed mod goes on that mod's row as its "Update" button.
    std::vector<int> updateOf(details->addOns.size(), -1);
    std::vector<bool> onModRow(nxdb.rows.size(), false);
    for (size_t r = 0; r < nxdb.rows.size(); r++)
    {
        const NxdbRow & row = nxdb.rows[r];
        if (row.action != NxdbRow::Action::Update && row.action != NxdbRow::Action::Installing)
        {
            continue;
        }
        for (size_t i = 0; i < details->addOns.size(); i++)
        {
            if (details->addOns[i].kind == GameAddOn::Kind::Mod && updateOf[i] < 0 && Lowered(details->addOns[i].name) == Lowered(row.name))
            {
                updateOf[i] = static_cast<int>(r);
                onModRow[r] = true;
                break;
            }
        }
    }
    auto modRow = [&](size_t i) {
        const int update = updateOf[i];
        return ModRow(details->addOns[i], i, locked, update >= 0 ? &nxdb.rows[update] : nullptr, update >= 0 ? static_cast<size_t>(update) : 0);
    };
    std::string active, available, fixes;
    size_t activeCount = 0, availableCount = 0, fixCount = 0;
    size_t kindCount[3] = {}; // mod, cheat, patch
    size_t incompatibleCount = 0;
    auto countKind = [&kindCount](const std::string & category) {
        const std::string kind = FilterKind(category);
        kindCount[kind == "cheat" ? 1 : kind == "patch" ? 2 : 0]++;
    };
    for (size_t i = 0; i < details->addOns.size(); i++)
    {
        const GameAddOn & addOn = details->addOns[i];
        if (addOn.kind != GameAddOn::Kind::Mod)
        {
            continue;
        }
        countKind(addOn.category);
        incompatibleCount += addOn.versionWarning.empty() ? 0 : 1;
        if (addOn.fix)
        {
            fixes += modRow(i);
            fixCount++;
        }
        else
        {
            (addOn.enabled ? active : available) += modRow(i);
            (addOn.enabled ? activeCount : availableCount)++;
        }
    }
    // The catalog's entries not installed yet sit with the mods that are off; the installed ones are already listed
    for (size_t i = 0; i < nxdb.rows.size(); i++)
    {
        if (nxdb.rows[i].action != NxdbRow::Action::Installed && !onModRow[i])
        {
            available += NxdbRowRml(nxdb.rows[i], i, locked);
            availableCount++;
            countKind(nxdb.rows[i].category);
            incompatibleCount += !nxdb.rows[i].versions.empty() && !nxdb.rows[i].compatible ? 1 : 0;
        }
    }
    const size_t total = activeCount + availableCount + fixCount;
    // How many are on and how many could be: two small pills, the first with a dot in the accent color
    std::string summary;
    if (activeCount != 0)
    {
        summary += "<div class=\"mods-pill active\"><div class=\"mods-pill-dot\"/><div>" + Encoded(TrCount("%n active", "%n active", activeCount)) + "</div></div>";
    }
    if (availableCount != 0)
    {
        summary += "<div class=\"mods-pill\"><div>" + Encoded(TrCount("%n available", "%n available", availableCount)) + "</div></div>";
    }
    std::string page;
    if (total != 0)
    {
        rml += "<div class=\"mods-head\"><div class=\"mods-head-icon\"><img src=\"images/layers.png\"/></div><div class=\"mods-head-title\">" +
               Encoded(Tr("Mods & cheats")) + "</div>" + summary + "</div>";
        if (activeCount != 0)
        {
            rml += "<div class=\"mod-group-items shown\">" + active + "</div>";
        }
        rml += "<div class=\"all-mods\"><img class=\"all-mods-icon\" src=\"images/view-list.png\"/><div class=\"all-mods-label\">" +
               Encoded(Tr("Show all mods")) + " <span>(" + std::to_string(total) + ")</span></div><img class=\"all-mods-arrow\" src=\"images/chevron-down.png\"/></div>";

        const size_t kinds = (kindCount[0] != 0) + (kindCount[1] != 0) + (kindCount[2] != 0);
        if (kinds > 1 || total >= SearchShownFrom || incompatibleCount != 0)
        {
            page += "<div class=\"mods-tools\">";
            if (kinds > 1)
            {
                page += "<div class=\"kind-chip\" data-kind=\"\">" + Encoded(Tr("All")) + " <span>" + std::to_string(total) + "</span></div>";
                const char * kindNames[3] = {"mod", "cheat", "patch"};
                const std::string kindLabels[3] = {Tr("Mods"), Tr("Cheats"), Tr("Patches")};
                for (size_t k = 0; k < 3; k++)
                {
                    if (kindCount[k] != 0)
                    {
                        page += "<div class=\"kind-chip\" data-kind=\"" + std::string(kindNames[k]) + "\">" + Encoded(kindLabels[k]) + " <span>" +
                                std::to_string(kindCount[k]) + "</span></div>";
                    }
                }
            }
            if (incompatibleCount != 0)
            {
                page += "<div class=\"compat-chip\" title=\"" + Encoded(Tr("Hide what is made for other versions of the game")) + "\">" +
                        Encoded(Tr("My version")) + "</div>";
            }
            if (total >= SearchShownFrom)
            {
                page += "<div class=\"mods-search-field\"><img src=\"images/search.png\"/><input type=\"text\" class=\"mods-search\" placeholder=\"" +
                        Encoded(Tr("Search")) + "\"/></div>";
            }
            page += "</div>";
        }
        if (activeCount != 0)
        {
            page += "<div class=\"mod-group\"><div class=\"mod-group-title\">" + Encoded(Tr("Active")) + "</div><div class=\"mod-group-count\">" +
                    std::to_string(activeCount) + "</div></div><div class=\"mod-group-items shown\">" + active + "</div>";
        }
        if (availableCount != 0)
        {
            page += "<div class=\"mod-group\"><div class=\"mod-group-title\">" + Encoded(Tr("Available")) + "</div><div class=\"mod-group-count\">" +
                    std::to_string(availableCount) + "</div></div><div class=\"mod-group-items shown\">" + available + "</div>";
        }
        if (fixCount != 0)
        {
            page += "<div class=\"mod-group collapsible fixes\" title=\"" + Encoded(Tr("Patches for bugs of the game, installed and turned on by NXEmu")) +
                    "\"><img class=\"mod-group-arrow\" src=\"images/chevron-down.png\"/><div class=\"mod-group-title\">" + Encoded(Tr("Game fixes")) +
                    "</div><div class=\"mod-group-count\">" + std::to_string(fixCount) + "</div></div>";
            page += "<div class=\"mod-group-items\">" + fixes + "</div>";
        }
    }
    else if (m_modsPage)
    {
        ShowModsPage(false); // nothing left to list
    }
    if (!nxdb.status.empty())
    {
        rml += "<div class=\"nxdb-error\">" + Encoded(nxdb.status) + "</div>";
        page += "<div class=\"nxdb-error\">" + Encoded(nxdb.status) + "</div>";
    }
    if (rml.empty())
    {
        rml = "<div class=\"details-note\">" + Encoded(Tr("No update, DLC or mod found for this game.")) + "</div>";
    }
    SetRml("mods-page-summary", summary);
    // Compared without UI-only state (folded groups, search input value) so toggling a group or typing never triggers
    // a full DOM rebuild; when a real rebuild happens for the same game, the scroll position stays
    const float scrollTop = sameGame ? m_panel->GetScrollTop() : 0.0f;
    bool rebuilt = false;
    if (rml != m_addonsRml)
    {
        m_addonsRml = rml;
        SetRml("details-addons", rml);
        rebuilt = true;
    }
    if (page != m_pageRml)
    {
        m_pageRml = page;
        if (Rml::Element * list = m_panel->GetElementById("details-mods-list"))
        {
            list->SetInnerRML(page);
            Rml::ElementList groups;
            list->GetElementsByClassName(groups, "collapsible");
            for (Rml::Element * group : groups)
            {
                group->SetClass("open", m_fixesOpen);
            }
            if (!m_search.empty())
            {
                Rml::ElementList inputs;
                list->GetElementsByClassName(inputs, "mods-search");
                if (!inputs.empty())
                {
                    inputs.front()->SetAttribute("value", m_search);
                }
            }
        }
        ApplyFilter();
        rebuilt = true;
    }
    if (rebuilt)
    {
        m_panel->SetScrollTop(scrollTop);
    }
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
