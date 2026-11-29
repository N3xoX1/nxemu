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
    GameDetailsPanel(Rml::Element * panel, std::function<void(size_t)> onToggleAddOn);

    void Clear();
    void ShowGame(const std::string & title, const std::string & iconSource, const GameHeader & header);
    // Puts the title ID back once "Copied" has been shown long enough
    void Update();
    void ShowDetails(const GameDetails * details, bool locked, bool canConfigure);

private:
    GameDetailsPanel(const GameDetailsPanel &) = delete;
    GameDetailsPanel & operator=(const GameDetailsPanel &) = delete;

    void SetRml(const char * id, const std::string & rml);
    void SetLocked(const char * id, bool locked, const std::string & lockedHint, const std::string & hint);

    Rml::Element * m_panel;
    std::string m_titleId;
    std::string m_bannerSource; // the picture the header banner shows
    uint64_t m_idCopiedUntil = 0;
};
