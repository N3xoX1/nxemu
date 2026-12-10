#include "ui_theme.h"
#include <RmlUi/Core/Log.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>

namespace
{
constexpr struct { const char * name; const char * dark; const char * light; } kColours[] = {
    {"canvas", "#070b14", "#f3f5f9"},
    {"chrome", "#0a0f1a", "#e9edf4"},
    {"chrome-clear", "#0a0f1a33", "#e9edf433"},
    {"chrome-veil", "#0a0f1af2", "#e9edf4f2"},
    {"surface", "#0f1a2b", "#ffffff"},
    {"veil", "#070b14e1", "#f3f5f9e6"},
    {"badge", "#0f1a2be1", "#fffffff2"},
    {"raised", "#18233a", "#f1f4f9"},
    {"hover", "#1b2a44", "#e2eaf5"},
    {"selection", "#16305a", "#dceaff"},
    {"border", "#24344f", "#cbd5e1"},
    {"border-strong", "#3d5a8a", "#8fa3bf"},
    {"control", "#19212c", "#ffffff"},
    {"control-hover", "#252e3b", "#e2eaf5"},
    {"control-border", "#232c39", "#dfe5ed"},
    {"control-separator", "#222b37", "#e2e8f0"},
    {"frame-border", "#1a2434", "#dfe5ed"},
    {"frame-border-hover", "#2a3546", "#c3cddb"},
    {"text", "#e6ebf2", "#172033"},
    {"text-secondary", "#b4bfce", "#354760"},
    {"text-muted", "#8f9bb0", "#52637a"},
    {"text-disabled", "#6f7d92", "#6b778b"},
    {"accent", "#2f7df6", "#1766d9"},
    {"accent-hover", "#4a90ff", "#0b55c1"},
    {"accent-text", "#8fb8ff", "#1758aa"},
    {"accent-soft", "#2f7df640", "#1766d926"},
    {"on-accent", "#ffffff", "#ffffff"},
    {"success", "#4ade80", "#18703d"},
    {"success-fill", "#4ade80b0", "#18703db0"},
    {"accent-fill", "#2f7df6b0", "#1766d9b0"},
    {"success-surface", "#153f2a", "#e1f3e7"},
    {"warning", "#f0b35a", "#8a500b"},
    {"warning-surface", "#43330f", "#fff3d9"},
    {"warning-border", "#80542d", "#d4a254"},
    {"danger", "#ff9d9d", "#b52e3f"},
    {"danger-surface", "#3b202b", "#fce6eb"},
    {"danger-button", "#b3403f", "#b3403f"},
    {"danger-hover", "#872735", "#942f3e"},
    {"violet", "#c9b4ff", "#6840a1"},
    {"violet-surface", "#271c4a", "#eee7fa"},
    // The console's software keyboard looks the same whatever nxemu's theme.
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
}

struct UiThemeFileInterface::File
{
    Rml::FileHandle delegate = 0;
    std::string source;
    size_t position = 0;
};

bool UiThemeFileInterface::SetLight(bool light)
{
    if (m_light == light) return false;
    m_light = light;
    return true;
}

std::string UiThemeFileInterface::Resolve(std::string_view source, bool light)
{
    std::string resolved;
    resolved.reserve(source.size());
    size_t cursor = 0;
    size_t at;
    while ((at = source.find("var(--", cursor)) != std::string_view::npos)
    {
        const size_t end = source.find(')', at + 6);
        if (end == std::string_view::npos) break;
        resolved.append(source.substr(cursor, at - cursor));
        const std::string_view name = source.substr(at + 6, end - at - 6);
        const auto colour = std::find_if(std::begin(kColours), std::end(kColours), [&](const auto & item) { return name == item.name; });
        if (colour == std::end(kColours))
        {
            Rml::Log::Message(Rml::Log::LT_ERROR, "Unknown UI palette colour: %.*s", static_cast<int>(name.size()), name.data());
            resolved.append(source.substr(at, end - at + 1));
        }
        else
        {
            resolved.append(light ? colour->light : colour->dark);
        }
        cursor = end + 1;
    }
    resolved.append(source.substr(cursor));
    return resolved;
}

Rml::FileHandle UiThemeFileInterface::Open(const Rml::String & path)
{
    auto file = std::make_unique<File>();
    if (path.ends_with(".rcss"))
    {
        if (!m_delegate.LoadFile(path, file->source)) return 0;
        file->source = Resolve(file->source, m_light);
    }
    else
    {
        file->delegate = m_delegate.Open(path);
        if (file->delegate == 0) return 0;
    }
    return reinterpret_cast<Rml::FileHandle>(file.release());
}

void UiThemeFileInterface::Close(Rml::FileHandle handle)
{
    std::unique_ptr<File> file(reinterpret_cast<File *>(handle));
    if (file->delegate) m_delegate.Close(file->delegate);
}

size_t UiThemeFileInterface::Read(void * buffer, size_t size, Rml::FileHandle handle)
{
    auto & file = *reinterpret_cast<File *>(handle);
    if (file.delegate) return m_delegate.Read(buffer, size, file.delegate);
    const size_t count = std::min(size, file.source.size() - file.position);
    if (count) std::memcpy(buffer, file.source.data() + file.position, count);
    file.position += count;
    return count;
}

bool UiThemeFileInterface::Seek(Rml::FileHandle handle, long offset, int origin)
{
    auto & file = *reinterpret_cast<File *>(handle);
    if (file.delegate) return m_delegate.Seek(file.delegate, offset, origin);
    if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END) return false;
    const auto base = static_cast<int64_t>(origin == SEEK_CUR ? file.position : origin == SEEK_END ? file.source.size() : 0);
    const int64_t position = base + offset;
    if (position < 0 || static_cast<uint64_t>(position) > file.source.size()) return false;
    file.position = static_cast<size_t>(position);
    return true;
}

size_t UiThemeFileInterface::Tell(Rml::FileHandle handle)
{
    auto & file = *reinterpret_cast<File *>(handle);
    return file.delegate ? m_delegate.Tell(file.delegate) : file.position;
}

size_t UiThemeFileInterface::Length(Rml::FileHandle handle)
{
    auto & file = *reinterpret_cast<File *>(handle);
    return file.delegate ? m_delegate.Length(file.delegate) : file.source.size();
}
