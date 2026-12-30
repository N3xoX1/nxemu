#pragma once
#include "loading_continue_offer.h"
#include "loading_time_estimate.h"
#include <nxemu-module-spec/base.h>
#include <string>
#include <vector>

class UiRenderer;
nxinterface IRomInfo;
namespace Rml
{
class Element;
}

class LoadingScreen
{
public:
    LoadingScreen(Rml::Element * panel, UiRenderer & renderer);
    ~LoadingScreen();

    void Reset();
    bool HasGame() const { return m_hasGame; }
    void Announce(const std::string & title, const std::string & iconSource, std::vector<uint8_t> cachedIcon = {});
    bool KeepLibraryIcon(const std::string & iconSource);
    void SetGame(IRomInfo & info);
    void Update();
    // The player chose to start the game now; false when the button was not offered.
    bool RequestContinue();
    // What the launch waits for before the game opens (a download), shown instead of "Opening"; empty for none.
    void SetNote(std::string note) { m_note = std::move(note); }

private:
    LoadingScreen(const LoadingScreen &) = delete;
    LoadingScreen & operator=(const LoadingScreen &) = delete;

    void SetImage(const char * id, std::vector<uint8_t> encoded);
    void SetText(const char * id, const std::string & text);
    void SetStatus(const std::string & text, const std::string & count = {});
    void SetProgress(int percent);

    Rml::Element * m_panel;
    UiRenderer & m_renderer;
    std::vector<std::string> m_images;
    std::string m_title;
    std::string m_note;
    int m_announcedTick = 0;
    bool m_hasGame = false;
    bool m_canContinue = false;
    bool m_continueRequested = false;
    LoadingContinueOffer m_continueOffer;
    LoadingTimeEstimate m_timeEstimate;
};
