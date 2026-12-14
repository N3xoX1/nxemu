#pragma once
#include <string_view>

// A colour applets.rcss names as var(--name), for nxemu's dark and light themes.
struct AppletColour
{
    const char * name;
    const char * dark;
    const char * light;
};

// The applet colour of that name, or nullptr when it is not one.
const AppletColour * FindAppletColour(std::string_view name);
