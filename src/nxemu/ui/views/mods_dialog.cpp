#include "mods_dialog.h"
#include "rml_events.h"
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/StringUtilities.h>
#include <algorithm>
#include <cctype>
#include <common/shell_open.h>
#include <map>
#include <nxemu/ui/i18n/translation.h>
#include <nxemu/ui/library/addon_kind.h>

namespace
{
std::string Encoded(const std::string & text)
{
    return Rml::StringUtilities::EncodeRml(text);
}

std::string Lowered(const std::string & text)
{
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string Uppered(const std::string & text)
{
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

std::string LanguageDisplayName(const std::string & code)
{
    if (code == "fr") return "Français (FR)";
    if (code == "en") return "English (EN)";
    if (code == "es") return "Español (ES)";
    if (code == "de") return "Deutsch (DE)";
    if (code == "it") return "Italiano (IT)";
    if (code == "pt") return "Português (PT)";
    if (code == "ja") return "日本語 (JA)";
    if (code == "ko") return "한국어 (KO)";
    if (code == "zh") return "中文 (ZH)";
    if (code == "ru") return "Русский (RU)";
    return Uppered(code);
}

std::string CategoryLabel(const std::string & category, bool fix)
{
    if (fix) return Tr("Fix");
    if (category == "patch") return Tr("Patch");
    if (category == "cheat") return Tr("Cheat");
    if (category == "translation") return Tr("Translation");
    return Tr("Mod");
}

std::string CategoryClass(const std::string & category, bool fix)
{
    if (fix) return "cat-fix";
    if (category == "patch") return "cat-patch";
    if (category == "cheat") return "cat-cheat";
    if (category == "translation") return "cat-translation";
    return "cat-mod";
}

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
} // namespace

ModsDialog::ModsDialog(UiWindow & window, const std::filesystem::path & assets, Host host) :
    Dialog(window, assets / "mods_dialog.rml", 760.0f, 1060, 700),
    m_host(std::move(host))
{
}

void ModsDialog::OpenForGame(uint64_t programId, const std::string & gameTitle)
{
    m_filterProgramId = programId;
    m_filterGameTitle = gameTitle;
    m_selectedGameId = programId;
    m_selectedGameTitle = gameTitle;
    m_kindFilter.clear();
    m_langFilter.clear();
    m_compatOnly = false;
    m_search.clear();
    m_dirty = true;
    if (IsVisible())
    {
        Rebuild();
    }
    else
    {
        Show();
    }
}

void ModsDialog::OpenCollection()
{
    m_filterProgramId = 0;
    m_filterGameTitle.clear();
    m_kindFilter.clear();
    m_langFilter.clear();
    m_compatOnly = false;
    m_search.clear();
    m_dirty = true;
    if (IsVisible())
    {
        Rebuild();
    }
    else
    {
        Show();
    }
}

void ModsDialog::Refresh()
{
    if (IsVisible())
    {
        m_dirty = true;
    }
}

void ModsDialog::OnOpen()
{
    m_lastBodyRml.clear();
    m_lastToolbarRml.clear();
    m_lastGameFilterRml.clear();
    SetTitle(Tr("Mods & cheats"));

    if (Rml::Element * search = Document()->GetElementById("mods-search"))
    {
        UiEvents::Listen(search, "change", [this](Rml::Event & event) {
            m_search = Lowered(event.GetParameter<Rml::String>("value", ""));
            ApplyFilter();
        });
    }

    if (Rml::Element * gameFilter = Document()->GetElementById("mods-game-filter"))
    {
        UiEvents::Listen(gameFilter, "click", [this](Rml::Event & event) {
            if (UiEvents::ClosestWithClass(event.GetTargetElement(), "game-filter-clear") != nullptr)
            {
                m_filterProgramId = 0;
                m_filterGameTitle.clear();
                m_dirty = true;
            }
        });
        UiEvents::Listen(gameFilter, "change", [this](Rml::Event & event) {
            Rml::Element * target = event.GetTargetElement();
            if (target == nullptr || !target->IsClassSet("mods-game-select"))
            {
                return;
            }
            const Rml::String val = event.GetParameter<Rml::String>("value", "0");
            const uint64_t picked = std::strtoull(val.c_str(), nullptr, 16);
            if (picked == m_filterProgramId)
            {
                return;
            }
            m_filterProgramId = picked;
            m_filterGameTitle.clear();
            for (const auto & [id, title] : m_games)
            {
                if (id == picked)
                {
                    m_filterGameTitle = title;
                    break;
                }
            }
            m_dirty = true;
        });
    }

    UiEvents::Listen(Document()->GetElementById("mods-toolbar"), "click", [this](Rml::Event & event) {
        Rml::Element * target = event.GetTargetElement();
        if (Rml::Element * langOpt = UiEvents::ClosestWithClass(target, "lang-option"); langOpt != nullptr)
        {
            m_kindFilter = "translation";
            m_langFilter = langOpt->GetAttribute<Rml::String>("data-lang", "");
            m_dirty = true;
            return;
        }
        if (Rml::Element * viewBtn = UiEvents::ClosestWithClass(target, "view-btn"); viewBtn != nullptr)
        {
            const bool list = viewBtn->GetAttribute<Rml::String>("data-view", "grid") == "list";
            if (list != m_listView)
            {
                m_listView = list;
                ApplyFilter();
            }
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
            const std::string kind = chip->GetAttribute<Rml::String>("data-kind", "");
            if (kind != "translation")
            {
                m_langFilter.clear();
            }
            else if (m_kindFilter == "translation" && !m_langFilter.empty())
            {
                m_langFilter.clear();
                m_dirty = true;
                return;
            }
            m_kindFilter = kind;
            ApplyFilter();
            return;
        }
    });

    UiEvents::Listen(Document()->GetElementById("mods-body"), "click", [this](Rml::Event & event) {
        Rml::Element * target = event.GetTargetElement();
        if (Rml::Element * gameLink = UiEvents::ClosestWithClass(target, "mod-card-game"); gameLink != nullptr && gameLink->IsClassSet("clickable"))
        {
            const int idx = gameLink->GetAttribute<int>("data-entry", -1);
            if (idx >= 0 && static_cast<size_t>(idx) < m_entries.size())
            {
                m_filterProgramId = m_entries[idx].programId;
                m_filterGameTitle = m_entries[idx].gameTitle;
                m_dirty = true;
            }
            return;
        }
        if (Rml::Element * head = UiEvents::ClosestWithClass(target, "mods-section-head"); head != nullptr && head->IsClassSet("collapsible"))
        {
            m_fixesOpen = !m_fixesOpen;
            head->SetClass("open", m_fixesOpen);
            if (Rml::Element * grid = Document()->GetElementById("mods-fixes-grid"))
            {
                grid->SetClass("folded", !m_fixesOpen);
            }
            return;
        }
        if (Rml::Element * link = UiEvents::ClosestWithClass(target, "meta-link"); link != nullptr)
        {
            const Rml::String url = link->GetAttribute<Rml::String>("data-url", "");
            if (url.rfind("https://", 0) == 0)
            {
                ShellOpen(url.c_str());
            }
            return;
        }
        if (Rml::Element * btn = UiEvents::ClosestWithClass(target, "mod-install-btn"); btn != nullptr && !btn->IsClassSet("locked"))
        {
            const int idx = btn->GetAttribute<int>("data-entry", -1);
            if (idx >= 0 && static_cast<size_t>(idx) < m_entries.size() && m_host.install)
            {
                const Entry & e = m_entries[idx];
                m_host.install(e.programId, e.name, e.external);
            }
            return;
        }
        if (Rml::Element * btn = UiEvents::ClosestWithClass(target, "mod-cancel-btn"); btn != nullptr)
        {
            const int idx = btn->GetAttribute<int>("data-entry", -1);
            if (idx >= 0 && static_cast<size_t>(idx) < m_entries.size() && m_host.cancel)
            {
                const Entry & e = m_entries[idx];
                m_host.cancel(e.programId, e.name);
            }
            return;
        }
        if (Rml::Element * btn = UiEvents::ClosestWithClass(target, "mod-uninstall-btn"); btn != nullptr && !btn->IsClassSet("locked"))
        {
            const int idx = btn->GetAttribute<int>("data-entry", -1);
            if (idx >= 0 && static_cast<size_t>(idx) < m_entries.size() && m_host.uninstall)
            {
                const Entry & e = m_entries[idx];
                m_host.uninstall(e.programId, e.name);
            }
            return;
        }
        if (Rml::Element * sw = UiEvents::ClosestWithClass(target, "mod-switch"); sw != nullptr && !sw->IsClassSet("locked"))
        {
            const int addon = sw->GetAttribute<int>("data-addon", -1);
            if (addon >= 0 && m_host.toggleAddOn)
            {
                m_host.toggleAddOn(static_cast<size_t>(addon));
                m_dirty = true;
            }
            return;
        }
        if (Rml::Element * choice = UiEvents::ClosestWithClass(target, "param-choice"); choice != nullptr && !choice->IsClassSet("locked") && !choice->IsClassSet("selected"))
        {
            const int addon = choice->GetAttribute<int>("data-addon", -1);
            if (addon >= 0 && m_host.setParam)
            {
                m_host.setParam(static_cast<size_t>(addon), choice->GetAttribute<Rml::String>("data-param", ""), choice->GetAttribute<Rml::String>("data-value", ""));
                m_dirty = true;
            }
            return;
        }
    });

    m_dirty = true;
    Rebuild();
}

void ModsDialog::OnUpdate()
{
    if (m_dirty)
    {
        m_dirty = false;
        Rebuild();
    }
}

void ModsDialog::OnCommand(const std::string & command)
{
    if (command == "refresh" && m_host.checkNow)
    {
        m_host.checkNow();
        m_dirty = true;
    }
}

std::string ModsDialog::CardRml(const Entry & entry, size_t index, bool showGame, bool locked) const
{
    const std::string kind = entry.category.empty() ? "mod" : entry.category;
    const bool isInstalled = entry.installedLocally || entry.action == NxdbRow::Action::Installed || entry.action == NxdbRow::Action::Update;
    const bool incompatible = entry.compat == Compat::Mismatch;
    std::string langsAttr = " ";
    for (const std::string & l : entry.languages)
    {
        langsAttr += Lowered(l) + " ";
    }
    const std::string searchText = Lowered(entry.name + " " + entry.gameTitle + " " + entry.description + " " + entry.author);

    std::string rml = "<div class=\"mod-card" + std::string(entry.highlight ? " highlight" : "") + (incompatible ? " incompatible" : "") +
                      "\" data-kind=\"" + Encoded(kind) + "\" data-langs=\"" + Encoded(langsAttr) + "\" data-installed=\"" + (isInstalled ? "1" : "0") +
                      "\" data-search=\"" + Encoded(searchText) + "\"" + (incompatible ? " data-incompatible=\"1\"" : "") + ">";

    // Visual banner header
    const std::string & art = !entry.previewImage.empty() ? entry.previewImage : entry.gameIcon;
    rml += "<div class=\"mod-card-banner\">";
    if (!art.empty())
    {
        const std::string bg = !entry.previewImage.empty() ? entry.previewImage : "nxblur:" + entry.gameIcon;
        rml += "<div class=\"mod-card-banner-bg\" style=\"decorator: image(" + Encoded(bg) + " cover center center);\"/>";
        rml += "<div class=\"mod-card-banner-scrim\"/>";
    }
    rml += "<div class=\"mod-card-thumb-wrap\">";
    if (!art.empty())
    {
        rml += "<img class=\"mod-card-thumb\" src=\"" + Encoded(art) + "\"/>";
    }
    else
    {
        rml += "<img class=\"mod-card-thumb-fallback\" src=\"images/layers.png\"/>";
    }
    rml += "</div>";

    rml += "<div class=\"mod-card-header-info\">";
    rml += "<div class=\"mod-card-name\" title=\"" + Encoded(entry.name) + "\">" + Encoded(entry.name) + "</div>";
    if (!entry.gameTitle.empty())
    {
        const std::string subtitle = entry.gameTitle + (entry.gameVersion.empty() ? "" : " · v" + entry.gameVersion);
        if (showGame)
        {
            rml += "<div class=\"mod-card-game clickable\" data-entry=\"" + std::to_string(index) + "\" title=\"" + Encoded(Tr("Filter to this game")) + "\">" +
                   Encoded(subtitle) + "</div>";
        }
        else
        {
            rml += "<div class=\"mod-card-game\">" + Encoded(subtitle) + "</div>";
        }
    }
    rml += "</div>";

    // Compact badges on the right
    rml += "<div class=\"mod-card-badges\">";
    std::string catText = AddOnKindLabel(kind, entry.fix, entry.tags, "");
    if (kind == "translation" && !entry.languages.empty())
    {
        catText += " · " + Uppered(entry.languages.front());
    }
    rml += "<div class=\"mod-badge " + CategoryClass(kind, entry.fix) + "\"><div>" + Encoded(catText) + "</div></div>";
    if (entry.compat == Compat::Match)
    {
        rml += "<div class=\"mod-badge compat-match\" title=\"" + Encoded(Tr("Made for your version") + (entry.versions.empty() ? "" : " (" + entry.versions + ")")) + "\"><div>" +
               Encoded(Tr("Compatible")) + "</div></div>";
    }
    else if (entry.compat == Compat::Mismatch)
    {
        rml += "<div class=\"mod-badge compat-mismatch\" title=\"" + Encoded(Tr("Made for") + " " + entry.versions) + "\"><div>" +
               Encoded(Tr("Other version")) + "</div></div>";
    }
    rml += "</div></div>";

    // Card content (only rendered if there is description, compat warning, params, or error)
    const bool hasParams = entry.installedLocally && entry.addOnIndex != ~size_t(0) && !entry.params.empty();
    const bool hasContent = !entry.description.empty() || (incompatible && !entry.versions.empty()) || hasParams || !entry.error.empty();
    rml += "<div class=\"mod-card-content" + std::string(hasContent ? "" : " empty") + "\">";
    if (!entry.description.empty())
    {
        rml += "<div class=\"mod-card-desc\" title=\"" + Encoded(entry.description) + "\">" + Encoded(entry.description) + "</div>";
    }
    if (incompatible && !entry.versions.empty())
    {
        const std::string note = Tr("Made for") + " " + entry.versions;
        rml += "<div class=\"mod-card-compat-note\" title=\"" + Encoded(note) + "\">" + Encoded(note) + "</div>";
    }
    if (hasParams)
    {
        rml += "<div class=\"mod-card-params\">";
        for (const GameAddOnParam & param : entry.params)
        {
            const std::string label = param.label.empty() ? ParamLabel(param.name) : param.label;
            const bool paramLocked = locked && !param.live;
            rml += "<div class=\"mod-param-row\"><div class=\"mod-param-label\">" + Encoded(label) + "</div><div class=\"param-choices\">";
            for (const std::string & value : param.values)
            {
                const std::string text = param.unit.empty() ? value : value + " " + param.unit;
                rml += "<div class=\"param-choice" + std::string(value == param.value ? " selected" : "") + (paramLocked ? " locked" : "") +
                       "\" data-addon=\"" + std::to_string(entry.addOnIndex) + "\" data-param=\"" + Encoded(param.name) + "\" data-value=\"" + Encoded(value) + "\"><div>" +
                       Encoded(text) + "</div></div>";
            }
            rml += "</div></div>";
        }
        rml += "</div>";
    }
    if (!entry.error.empty())
    {
        rml += "<div class=\"mod-card-error\">" + Encoded(entry.error) + "</div>";
    }
    rml += "</div>";

    // Footer: toggle (if installed) + metadata with icons on the left, Install/Update/Uninstall/Progress on the right
    rml += "<div class=\"mod-card-footer\">";
    if (entry.installedLocally && entry.addOnIndex != ~size_t(0))
    {
        rml += "<div class=\"mod-switch" + std::string(entry.enabled ? " on" : "") + (locked ? " locked" : "") + "\" data-addon=\"" +
               std::to_string(entry.addOnIndex) + "\"><div class=\"mod-switch-track\"><div class=\"mod-switch-knob\"/></div><div>" +
               Encoded(entry.enabled ? Tr("Enabled") : Tr("Disabled")) + "</div></div>";
    }

    if (entry.inNxdb && entry.action == NxdbRow::Action::Installing)
    {
        const int pct = std::clamp(entry.percent, 0, 100);
        rml += "<div class=\"mod-progress-wrap\"><div class=\"mod-progress-track\"><div class=\"mod-progress-fill\" style=\"width: " +
               std::to_string(pct) + "%;\"/></div><div class=\"mod-progress-label\">" +
               (entry.percent >= 0 ? std::to_string(pct) + "%" : "...") + "</div></div>";
        rml += "<div class=\"mod-footer-actions\"><div class=\"mod-btn danger mod-cancel-btn\" data-entry=\"" + std::to_string(index) + "\"><div>" +
               Encoded(Tr("Cancel")) + "</div></div></div>";
    }
    else
    {
        // Metadata with icons cleanly placed to the left of the action buttons
        rml += "<div class=\"mod-footer-meta\">";
        if (!entry.author.empty())
        {
            std::string authorTip = entry.author;
            if (!entry.license.empty())
            {
                authorTip += " · " + entry.license;
            }
            rml += "<div class=\"meta-item\" title=\"" + Encoded(authorTip) + "\"><img src=\"images/user.png\"/><div class=\"meta-text\">" +
                   Encoded(entry.author) + "</div></div>";
        }
        if (!entry.sizeText.empty())
        {
            rml += "<div class=\"meta-item\" title=\"" + Encoded(entry.license.empty() ? entry.sizeText : entry.sizeText + " · " + entry.license) +
                   "\"><img src=\"images/archive.png\"/><div class=\"meta-text\">" + Encoded(entry.sizeText) + "</div></div>";
        }
        if (!entry.homepage.empty())
        {
            rml += "<div class=\"meta-link\" data-url=\"" + Encoded(entry.homepage) + "\" title=\"" + Encoded(entry.homepage) +
                   "\"><img src=\"images/globe.png\"/><div>" + Encoded(Tr("Homepage")) + "</div></div>";
        }
        rml += "</div>";

        rml += "<div class=\"mod-footer-actions\">";
        if (entry.inNxdb)
        {
            if (entry.action == NxdbRow::Action::Install)
            {
                rml += "<div class=\"mod-btn primary mod-install-btn" + std::string(locked ? " locked" : "") + "\" data-entry=\"" +
                       std::to_string(index) + "\"><div>" + Encoded(Tr("Install")) + "</div></div>";
            }
            else if (entry.action == NxdbRow::Action::Update)
            {
                rml += "<div class=\"mod-btn primary mod-install-btn" + std::string(locked ? " locked" : "") + "\" data-entry=\"" +
                       std::to_string(index) + "\"><div>" + Encoded(Tr("Update")) + "</div></div>";
                if (entry.managedByNxdb && entry.external)
                {
                    rml += "<div class=\"mod-btn danger mod-uninstall-btn" + std::string(locked ? " locked" : "") + "\" data-entry=\"" +
                           std::to_string(index) + "\"><div>" + Encoded(Tr("Uninstall")) + "</div></div>";
                }
            }
            else if (entry.action == NxdbRow::Action::Installed)
            {
                if (entry.managedByNxdb && entry.external)
                {
                    rml += "<div class=\"mod-btn danger mod-uninstall-btn" + std::string(locked ? " locked" : "") + "\" data-entry=\"" +
                           std::to_string(index) + "\"><div>" + Encoded(Tr("Uninstall")) + "</div></div>";
                }
                else if (!entry.installedLocally)
                {
                    rml += "<div class=\"mod-state-text\">" + Encoded(Tr("Installed")) + "</div>";
                }
            }
            else if (entry.action == NxdbRow::Action::Blocked)
            {
                rml += "<div class=\"mod-state-text\" title=\"" + Encoded(Tr("A mod folder with this name already exists and was not installed by NXDB")) + "\">" +
                       Encoded(Tr("Local folder")) + "</div>";
            }
        }
        else if (entry.installedLocally)
        {
            rml += "<div class=\"mod-state-text\">" + Encoded(Tr("Local mod")) + "</div>";
        }
        rml += "</div>";
    }
    rml += "</div></div>";
    return rml;
}

void ModsDialog::Rebuild()
{
    if (!IsVisible() || !m_host.buildSnapshot)
    {
        return;
    }

    Snapshot snap = m_host.buildSnapshot(m_filterProgramId);
    m_entries = std::move(snap.entries);
    m_games = std::move(snap.games);
    const bool showGame = (m_filterProgramId == 0);

    // Header game selector dropdown (clean <select> with All games + games in collection that have mods)
    std::string filterRml = "<select class=\"mods-game-select\">";
    filterRml += "<option value=\"0\"" + std::string(m_filterProgramId == 0 ? " selected=\"selected\"" : "") + ">" + Encoded(Tr("All games")) + "</option>";
    for (const auto & [id, title] : m_games)
    {
        char hex[17];
        std::snprintf(hex, sizeof(hex), "%016llX", static_cast<unsigned long long>(id));
        filterRml += "<option value=\"" + std::string(hex) + "\"" + (id == m_filterProgramId ? " selected=\"selected\"" : "") + ">" + Encoded(title) + "</option>";
    }
    filterRml += "</select>";
    if (m_filterProgramId != 0)
    {
        filterRml += "<div class=\"game-filter-clear\" title=\"" + Encoded(Tr("Show mods for all games")) + "\"><div>&#xD7;</div></div>";
    }
    if (filterRml != m_lastGameFilterRml)
    {
        m_lastGameFilterRml = filterRml;
        if (Rml::Element * el = Document()->GetElementById("mods-game-filter"))
        {
            el->SetInnerRML(filterRml);
        }
    }

    // Count categories and translation languages
    size_t totalVisible = 0, modCount = 0, patchCount = 0, cheatCount = 0, transCount = 0, installedCount = 0, incompatibleCount = 0;
    std::map<std::string, size_t> langCounts;
    std::string mainCards, fixCards;
    size_t fixCount = 0;

    for (size_t i = 0; i < m_entries.size(); i++)
    {
        const Entry & e = m_entries[i];
        if (e.fix)
        {
            fixCount++;
            fixCards += CardRml(e, i, showGame, snap.locked);
            continue;
        }
        totalVisible++;
        if (e.category == "patch") patchCount++;
        else if (e.category == "cheat") cheatCount++;
        else if (e.category == "translation")
        {
            transCount++;
            for (const std::string & l : e.languages)
            {
                langCounts[Lowered(l)]++;
            }
        }
        else modCount++;

        if (e.installedLocally || e.action == NxdbRow::Action::Installed || e.action == NxdbRow::Action::Update)
        {
            installedCount++;
        }
        if (e.compat == Compat::Mismatch)
        {
            incompatibleCount++;
        }
        mainCards += CardRml(e, i, showGame, snap.locked);
    }

    if (!m_langFilter.empty() && langCounts.find(m_langFilter) == langCounts.end())
    {
        m_langFilter.clear();
    }

    // Toolbar: filter icon + flat category tabs + Translations hover language menu + My version + Grid/List switch
    std::string toolbar = "<img class=\"toolbar-filter-icon\" src=\"images/sliders.png\"/>";
    auto addChip = [&](const char * kind, const std::string & label, size_t count) {
        toolbar += "<div class=\"filter-chip kind-chip\" data-kind=\"" + std::string(kind) + "\"><div>" + Encoded(label) +
                   "</div><div class=\"chip-count\">" + std::to_string(count) + "</div></div>";
    };
    addChip("", Tr("All"), totalVisible);
    if (modCount != 0) addChip("mod", Tr("Mods"), modCount);
    if (patchCount != 0) addChip("patch", Tr("Patches"), patchCount);
    if (cheatCount != 0) addChip("cheat", Tr("Cheats"), cheatCount);
    if (transCount != 0)
    {
        std::string transLabel = Tr("Translations");
        if (!m_langFilter.empty())
        {
            transLabel += " · " + Uppered(m_langFilter);
        }
        toolbar += "<div class=\"lang-dropdown-wrap\">";
        toolbar += "<div class=\"filter-chip kind-chip\" data-kind=\"translation\"><div>" + Encoded(transLabel) +
                   "</div><div class=\"chip-count\">" + std::to_string(transCount) + "</div>";
        if (!langCounts.empty())
        {
            toolbar += "<img class=\"chip-chevron\" src=\"images/chevron-down.png\"/>";
        }
        toolbar += "</div>";
        if (!langCounts.empty())
        {
            toolbar += "<div class=\"lang-dropdown-menu\">";
            toolbar += "<div class=\"lang-option" + std::string(m_kindFilter == "translation" && m_langFilter.empty() ? " selected" : "") +
                       "\" data-lang=\"\"><div>" + Encoded(Tr("All languages")) + "</div><div class=\"lang-option-count\">" + std::to_string(transCount) + "</div></div>";
            for (const auto & [code, cnt] : langCounts)
            {
                toolbar += "<div class=\"lang-option" + std::string(m_kindFilter == "translation" && m_langFilter == code ? " selected" : "") +
                           "\" data-lang=\"" + Encoded(code) + "\"><div>" + Encoded(LanguageDisplayName(code)) + "</div><div class=\"lang-option-count\">" +
                           std::to_string(cnt) + "</div></div>";
            }
            toolbar += "</div>";
        }
        toolbar += "</div>";
    }
    if (installedCount != 0)
    {
        toolbar += "<div class=\"toolbar-sep\"/>";
        addChip("installed", Tr("Installed"), installedCount);
    }
    toolbar += "<div class=\"toolbar-space\"/>";
    if (incompatibleCount != 0)
    {
        toolbar += "<div class=\"filter-chip compat-chip\" title=\"" + Encoded(Tr("Hide entries made for other game versions")) + "\"><div>" +
                   Encoded(Tr("My version")) + "</div></div>";
    }
    toolbar += "<div class=\"view-switch\">"
               "<div class=\"view-btn\" data-view=\"grid\" title=\"" + Encoded(Tr("Grid view")) + "\"><img src=\"images/view-grid.png\"/></div>"
               "<div class=\"view-btn\" data-view=\"list\" title=\"" + Encoded(Tr("List view")) + "\"><img src=\"images/view-list.png\"/></div>"
               "</div>";

    if (toolbar != m_lastToolbarRml)
    {
        m_lastToolbarRml = toolbar;
        if (Rml::Element * el = Document()->GetElementById("mods-toolbar"))
        {
            el->SetInnerRML(toolbar);
        }
    }

    // Status error banner
    if (Rml::Element * st = Document()->GetElementById("mods-status"))
    {
        st->SetClass("absent", snap.status.empty());
        st->SetInnerRML(Encoded(snap.status));
    }

    // Body
    std::string body;
    if (totalVisible != 0)
    {
        body += "<div id=\"mods-main-grid\" class=\"mods-grid\">" + mainCards + "</div>";
    }
    if (fixCount != 0)
    {
        body += "<div id=\"mods-fixes-head\" class=\"mods-section-head collapsible" + std::string(m_fixesOpen ? " open" : "") + "\" title=\"" +
                Encoded(Tr("Patches for bugs of the game, installed and turned on automatically by NXEmu")) +
                "\"><img class=\"mods-section-arrow\" src=\"images/chevron-down.png\"/><div>" + Encoded(Tr("Game fixes")) +
                "</div><div id=\"mods-fixes-count\" class=\"mods-section-count\">" + std::to_string(fixCount) + "</div></div>";
        body += "<div id=\"mods-fixes-grid\" class=\"mods-grid" + std::string(m_fixesOpen ? "" : " folded") + "\">" + fixCards + "</div>";
    }
    if (totalVisible == 0 && fixCount == 0)
    {
        body = "<div class=\"mods-empty\">" +
               Encoded(m_filterProgramId != 0 ? Tr("No mods, cheats or patches found for this game. Select All games above to browse your collection.")
                                              : Tr("No mods, cheats or patches found for the games in your collection.")) +
               "</div>";
    }
    else
    {
        body += "<div id=\"mods-no-match\" class=\"mods-empty absent\">" + Encoded(Tr("No matching mods or cheats.")) + "</div>";
    }

    if (body != m_lastBodyRml)
    {
        Rml::Element * bodyEl = Document()->GetElementById("mods-body");
        const float scrollTop = bodyEl != nullptr ? bodyEl->GetScrollTop() : 0.0f;
        m_lastBodyRml = body;
        if (bodyEl != nullptr)
        {
            bodyEl->SetInnerRML(body);
            bodyEl->SetScrollTop(scrollTop);
        }
    }

    // Footer info
    std::string footerInfo = snap.revision != 0 ? "NXDB r" + std::to_string(snap.revision) : "NXDB";
    if (snap.checking)
    {
        footerInfo += " · " + Tr("Checking for updates...");
    }
    SetText("mods-footer-info", footerInfo);

    ApplyFilter();
}

void ModsDialog::ApplyFilter()
{
    if (!IsVisible())
    {
        return;
    }
    if (Rml::Element * toolbar = Document()->GetElementById("mods-toolbar"))
    {
        Rml::ElementList chips;
        toolbar->GetElementsByClassName(chips, "kind-chip");
        for (Rml::Element * chip : chips)
        {
            chip->SetClass("selected", chip->GetAttribute<Rml::String>("data-kind", "") == m_kindFilter);
        }
        Rml::ElementList compat;
        toolbar->GetElementsByClassName(compat, "compat-chip");
        for (Rml::Element * chip : compat)
        {
            chip->SetClass("selected", m_compatOnly);
        }
        Rml::ElementList views;
        toolbar->GetElementsByClassName(views, "view-btn");
        for (Rml::Element * btn : views)
        {
            const bool isList = btn->GetAttribute<Rml::String>("data-view", "grid") == "list";
            btn->SetClass("active", isList == m_listView);
        }
    }
    if (Rml::Element * body = Document()->GetElementById("mods-body"))
    {
        body->SetClass("list-view", m_listView);
        auto filterGrid = [&](Rml::Element * grid) {
            size_t shown = 0;
            if (grid == nullptr)
            {
                return shown;
            }
            Rml::ElementList cards;
            grid->GetElementsByClassName(cards, "mod-card");
            for (Rml::Element * card : cards)
            {
                bool ok = true;
                if (m_kindFilter == "installed")
                {
                    ok = card->GetAttribute<Rml::String>("data-installed", "0") == "1";
                }
                else if (!m_kindFilter.empty())
                {
                    ok = card->GetAttribute<Rml::String>("data-kind", "") == m_kindFilter;
                    if (ok && m_kindFilter == "translation" && !m_langFilter.empty())
                    {
                        const Rml::String langs = card->GetAttribute<Rml::String>("data-langs", "");
                        ok = langs.find(" " + m_langFilter + " ") != Rml::String::npos;
                    }
                }
                if (ok && m_compatOnly && card->HasAttribute("data-incompatible"))
                {
                    ok = false;
                }
                if (ok && !m_search.empty())
                {
                    const Rml::String haystack = card->GetAttribute<Rml::String>("data-search", "");
                    ok = haystack.find(m_search) != Rml::String::npos;
                }
                card->SetClass("filtered", !ok);
                shown += ok ? 1 : 0;
            }
            return shown;
        };
        const size_t mainShown = filterGrid(Document()->GetElementById("mods-main-grid"));
        const size_t fixShown = filterGrid(Document()->GetElementById("mods-fixes-grid"));
        if (Rml::Element * head = Document()->GetElementById("mods-fixes-head"))
        {
            head->SetClass("absent", fixShown == 0);
        }
        if (Rml::Element * count = Document()->GetElementById("mods-fixes-count"))
        {
            count->SetInnerRML(std::to_string(fixShown));
        }
        if (Rml::Element * noMatch = Document()->GetElementById("mods-no-match"))
        {
            noMatch->SetClass("absent", mainShown + fixShown != 0);
        }
    }
}
