#pragma once
#include <cstdint>
#include <functional>
#include <nxemu/ui/library/game_details.h>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
class Element;
} // namespace Rml

// What NXDB offers for the shown game: its mods and the mods hosted by their authors, ready to install.
struct NxdbRow
{
    enum class Action
    {
        Install,
        Update,
        Installed,
        Installing,
        Blocked, // a mod folder of that name that NXDB did not install
    };
    std::string name;
    std::string category; // patch, cheat, mod, translation
    std::string description;
    std::string versions;    // the game versions it was made for, empty when not stated
    bool compatible = false; // made for the installed version
    std::string languages;
    std::string facts; // size, author, license
    std::string homepage;
    std::string error;
    Action action = Action::Install;
    int percent = -1;
    bool highlight = false; // a translation in the interface language
};

struct NxdbView
{
    std::vector<NxdbRow> rows;
    std::string shaderPack; // the downloaded pack, empty for none
    std::string status;     // why NXDB could not be read, empty when fine
};

// The header under the game's title: its publisher, small badges (text, hint shown on hover) and its title ID,
// copied by a click
struct GameHeader
{
    std::string publisher;
    std::vector<std::pair<std::string, std::string>> badges;
    std::string titleId;
};

class GameDetailsPanel
{
public:

    // onSetParam: add-on index, parameter name, value
    using SetParamCallback = std::function<void(size_t, const std::string &, const std::string &)>;

    GameDetailsPanel(Rml::Element * panel, std::function<void(size_t)> onToggleAddOn, SetParamCallback onSetParam, std::function<void(size_t)> onNxdbInstall,
                     std::function<void()> onOpenMods);

    void Clear();
    void ShowGame(const std::string & title, const std::string & iconSource, const GameHeader & header);
    // Puts the title ID back once "Copied" has been shown long enough
    void Update();
    void ShowDetails(const GameDetails * details, bool locked, bool canConfigure, const NxdbView & nxdb);

private:
    GameDetailsPanel(const GameDetailsPanel &) = delete;
    GameDetailsPanel & operator=(const GameDetailsPanel &) = delete;

    void SetRml(const char * id, const std::string & rml);
    void SetLocked(const char * id, bool locked, const std::string & lockedHint, const std::string & hint);

    // update: the catalog's newer copy of this mod (its index in the NXDB rows), shown as an "Update" button on the row
    std::string ModRow(const GameAddOn & addOn, size_t index, bool locked, const NxdbRow * update = nullptr, size_t updateIndex = 0) const;
    // The right end of a catalog row: its install or update button, or its state
    std::string NxdbAction(const NxdbRow & row, size_t index, bool locked) const;

    Rml::Element * m_panel;
    std::string m_shownPath;
    const GameDetails * m_details = nullptr;
    bool m_locked = false;
    bool m_canConfigure = false;
    std::string m_titleId;
    std::string m_bannerSource; // the picture the header banner shows
    uint64_t m_idCopiedUntil = 0;
    std::string m_addonsRml;
};
