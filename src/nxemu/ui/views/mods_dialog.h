#pragma once
#include "dialog.h"
#include "game_details_panel.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class UiWindow;

// Dedicated NXDB Mods & Cheats dialog (inspired by Lichii's Mod Store):
// opens pre-filtered to a game, or clear the game filter to browse mods/cheats/patches for the entire collection.
class ModsDialog final : public Dialog
{
public:
    enum class Compat
    {
        Unknown,
        Match,
        Mismatch,
    };

    struct Entry
    {
        uint64_t programId = 0;
        std::string gameTitle;
        std::string gameVersion;
        std::string gameIcon;
        std::string previewImage; // optional custom mod image; falls back to gameIcon
        std::string name;
        std::string category; // "mod", "patch", "cheat", "translation"
        bool fix = false;
        std::string tags; // what it does, comma-separated (NXDB "tags"; AddOnKindLabel)
        std::string description;
        std::string author;
        std::string license;
        std::string sizeText;
        std::string homepage;
        std::string versions;
        Compat compat = Compat::Unknown;
        std::vector<std::string> languages;
        bool highlight = false;

        // Local add-on state (populated for the currently selected game's add-ons)
        bool installedLocally = false;
        bool enabled = false;
        size_t addOnIndex = ~size_t(0);
        std::vector<GameAddOnParam> params;

        // NXDB catalog state
        bool inNxdb = false;
        bool external = false;
        NxdbRow::Action action = NxdbRow::Action::Install;
        int percent = -1;
        std::string error;
        bool managedByNxdb = false;
    };

    struct Snapshot
    {
        std::vector<Entry> entries;
        std::vector<std::pair<uint64_t, std::string>> games; // collection games for the game picker
        std::string status;
        uint32_t revision = 0;
        bool checking = false;
        bool locked = false; // emulation is running
    };

    struct Host
    {
        // filterProgramId == 0 returns entries for the entire library collection
        std::function<Snapshot(uint64_t filterProgramId)> buildSnapshot;
        std::function<void(uint64_t programId, const std::string & name, bool external)> install;
        std::function<void(uint64_t programId, const std::string & name)> cancel;
        std::function<void(uint64_t programId, const std::string & name)> uninstall;
        std::function<void(size_t addOnIndex)> toggleAddOn;
        std::function<void(size_t addOnIndex, const std::string & param, const std::string & value)> setParam;
        std::function<void()> checkNow;
    };

    ModsDialog(UiWindow & window, const std::filesystem::path & assets, Host host);

    void OpenForGame(uint64_t programId, const std::string & gameTitle);
    void OpenCollection();
    void Refresh();

protected:
    void OnOpen() override;
    void OnUpdate() override;
    void OnCommand(const std::string & command) override;

private:
    void Rebuild();
    void ApplyFilter();
    std::string CardRml(const Entry & entry, size_t index, bool showGame, bool locked) const;

    Host m_host;
    uint64_t m_filterProgramId = 0;
    std::string m_filterGameTitle;
    uint64_t m_selectedGameId = 0;
    std::string m_selectedGameTitle;

    std::string m_kindFilter; // "", "mod", "patch", "cheat", "translation", "installed"
    std::string m_langFilter; // "", "fr", "en", ... (used when m_kindFilter == "translation")
    bool m_compatOnly = false;
    bool m_listView = false;
    bool m_fixesOpen = false;
    std::string m_search;
    bool m_dirty = false;

    std::vector<Entry> m_entries;
    std::vector<std::pair<uint64_t, std::string>> m_games;
    std::string m_lastBodyRml;
    std::string m_lastToolbarRml;
    std::string m_lastGameFilterRml;
};
