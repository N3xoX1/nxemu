#pragma once
#include <nxemu/ui/i18n/translation.h>
#include <string>

// An add-on's kind as the add-ons lists show it, then what it does (NXDB mod.json "tags") or, for a translation, its
// languages: "Patch · Frame rate", "Translation · FR". category: "patch", "cheat", "translation" or "mod".
inline std::string AddOnTagLabel(const std::string & tag)
{
    if (tag == "fps") return Tr("Frame rate");
    if (tag == "resolution") return Tr("Resolution");
    if (tag == "aa") return Tr("Anti-aliasing");
    if (tag == "graphics") return Tr("Graphics");
    if (tag == "camera") return Tr("Camera");
    if (tag == "ui") return Tr("Interface");
    if (tag == "gameplay") return Tr("Gameplay");
    if (tag == "performance") return Tr("Performance");
    return tag;
}

inline std::string AddOnKindLabel(const std::string & category, bool fix, const std::string & tags, const std::string & languages)
{
    std::string label = fix                          ? Tr("Fix")
                        : category == "patch"        ? Tr("Patch")
                        : category == "cheat"        ? Tr("Cheat")
                        : category == "translation"  ? Tr("Translation")
                                                     : Tr("Mod");
    const std::string & list = category == "translation" ? languages : tags;
    for (size_t start = 0; start < list.size();)
    {
        size_t comma = list.find(',', start);
        if (comma == std::string::npos)
        {
            comma = list.size();
        }
        const std::string item = list.substr(start, comma - start);
        if (!item.empty())
        {
            std::string shown = category == "translation" ? item : AddOnTagLabel(item);
            if (category == "translation")
            {
                for (char & c : shown)
                {
                    c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
                }
            }
            label += " · " + shown;
        }
        start = comma + 1;
    }
    return label;
}
