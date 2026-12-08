#pragma once
#include <filesystem>
#include <vector>

struct SystemFont
{
    std::filesystem::path path;
    int faceIndex = 0;
};

std::vector<SystemFont> SystemFallbackFonts();
// The operating system's own interface font, for screens that should look like a console's rather than nxemu's.
std::vector<SystemFont> SystemInterfaceFont();
