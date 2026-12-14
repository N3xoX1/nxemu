#include "applet_palette.h"
#include <algorithm>
#include <iterator>

namespace
{
// The console's applets look the same whatever nxemu's theme, apart from the Mii screen, which follows it.
constexpr AppletColour kAppletColours[] = {
    {"osk-top", "#0000008c", "#0000008c"},
    {"osk-top-text", "#ffffff", "#ffffff"},
    {"osk-top-muted", "#ffffff80", "#ffffff80"},
    {"osk-line", "#ffffff", "#ffffff"},
    {"osk-caret", "#56accd", "#56accd"},
    {"osk-panel", "#f0f0f0", "#f0f0f0"},
    {"osk-key", "#e6e6e6", "#e6e6e6"},
    {"osk-key-special", "#d7d7d7", "#d7d7d7"},
    {"osk-key-dark", "#2d2d2d", "#2d2d2d"},
    {"osk-key-text", "#2d2d2d", "#2d2d2d"},
    {"osk-key-disabled", "#c9c9c9", "#c9c9c9"},
    {"osk-special-disabled", "#a2a2a2", "#a2a2a2"},
    {"osk-icon-disabled", "#9a9a9a", "#9a9a9a"},
    {"osk-ok", "#394fe7", "#394fe7"},
    {"osk-focus", "#ffffff", "#ffffff"},
    {"osk-focus-text", "#2d2d2d", "#2d2d2d"},
    {"osk-focus-border", "#48ffdd", "#48ffdd"},
    {"osk-focus-border-dim", "#00b5cd", "#00b5cd"},
    {"osk-rule", "#2d2d2d", "#2d2d2d"},
    {"osk-layouts-rule", "#8c8c8c", "#8c8c8c"},
    {"osk-split", "#afafaf", "#afafaf"},
    {"osk-list-line", "#d8d8d8", "#d8d8d8"},
    {"osk-list-focus", "#fdfdfd", "#fdfdfd"},
    {"osk-legend-line", "#abaeae", "#abaeae"},
    {"osk-badge", "#2d2d2d", "#2d2d2d"},
    {"osk-badge-text", "#ffffff", "#ffffff"},
    {"osk-led", "#b4b4b4", "#b4b4b4"},
    {"osk-led-on", "#a1ea48", "#a1ea48"},
    {"osk-player", "#73c800", "#73c800"},
    {"osk-player-edge", "#a8f042", "#a8f042"},
    {"osk-caps-off", "#c4c7ce", "#c4c7ce"},
    {"osk-dialog-veil", "#000000a8", "#000000a8"},
    {"osk-dialog", "#f0f0f0", "#f0f0f0"},
    {"osk-dialog-button", "#394fe7", "#394fe7"},
    {"osk-danger", "#d2283c", "#d2283c"},
    {"mii-bg-top", "#2a2d2f", "#cdd8dc"},
    {"mii-bg-bottom", "#343739", "#dee3e7"},
    {"mii-text", "#ffffff", "#2d2d2d"},
    {"mii-muted", "#a0a5a8", "#7b8285"},
    {"mii-rule", "#7a7f82", "#8c9597"},
    {"mii-footer", "#323232", "#f0f0f0"},
    {"mii-focus", "#60f8da", "#60f8da"},
    {"mii-focus-dim", "#2fc8b0", "#2fc8b0"},
    {"mii-blue", "#3150f0", "#3150f0"},
    {"err-page", "#ebebeb", "#ebebeb"},
    {"err-page-text", "#2d2d2d", "#2d2d2d"},
    {"err-page-muted", "#8c8c8c", "#8c8c8c"},
    {"err-page-rule", "#8c8c8c", "#8c8c8c"},
    {"err-dialog", "#2d2d2da6", "#2d2d2da6"},
    {"err-focus", "#1e1e1ea6", "#1e1e1ea6"},
    {"err-shade", "#00000066", "#00000066"},
    {"err-line", "#3c3c3c", "#3c3c3c"},
    {"err-rule", "#555555", "#555555"},
    {"err-text", "#ffffff", "#ffffff"},
    {"err-muted", "#c8c8c8", "#c8c8c8"},
};
} // namespace

const AppletColour * FindAppletColour(std::string_view name)
{
    const AppletColour * colour = std::find_if(std::begin(kAppletColours), std::end(kAppletColours), [&](const AppletColour & item) { return name == item.name; });
    return colour != std::end(kAppletColours) ? colour : nullptr;
}
