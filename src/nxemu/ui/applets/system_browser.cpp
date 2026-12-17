#include "system_browser.h"
#include <filesystem>
#include <string_view>

namespace
{

char Lower(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool StartsWith(std::string_view text, std::string_view prefix)
{
    if (text.size() < prefix.size())
    {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); i++)
    {
        if (Lower(text[i]) != prefix[i])
        {
            return false;
        }
    }
    return true;
}

// Only web addresses leave the emulator: never files or other schemes a game could name.
bool IsWebUrl(std::string_view url)
{
    return (StartsWith(url, "https://") && url.size() > 8) || (StartsWith(url, "http://") && url.size() > 7);
}

// The game's offline page, without the arguments after '?': only an HTML file the core extracted from the game.
std::string LocalPage(std::string_view url)
{
    const std::string_view file = url.substr(0, url.find('?'));
    const size_t dot = file.find_last_of('.');
    const std::string_view extension = dot == std::string_view::npos ? std::string_view() : file.substr(dot);
    if (!StartsWith(extension, ".htm") || (extension.size() != 4 && !(extension.size() == 5 && Lower(extension[4]) == 'l')))
    {
        return {};
    }
    // The file itself, not a link to a file elsewhere: the core checked the path stays in the game's pages.
    std::error_code error;
    const std::filesystem::path path(std::u8string(file.begin(), file.end()));
    return std::filesystem::symlink_status(path, error).type() == std::filesystem::file_type::regular ? std::string(file) : std::string();
}

// The page reads these from its own address, such as which of the game's actions the player has unlocked.
std::string PageArguments(std::string_view url)
{
    const size_t start = url.find('?');
    return start == std::string_view::npos ? std::string() : std::string(url.substr(start + 1));
}

} // namespace

SystemBrowser::SystemBrowser(Open open) :
    m_open(std::move(open))
{
}

void SystemBrowser::Close()
{
}

void SystemBrowser::OpenLocalWebPage(const char * local_url_utf8, void * extract_user_data, ExtractRomFsFn extract_romfs, void * open_user_data, OpenWebPageFn open_callback) const
{
    // The game's manual and help pages: extracted from the game the first time, then opened from the cache.
    if (extract_romfs != nullptr)
    {
        extract_romfs(extract_user_data);
    }
    const std::string_view url = local_url_utf8 != nullptr ? local_url_utf8 : "";
    const std::string page = LocalPage(url);
    if (!page.empty())
    {
        m_open(page, true, PageArguments(url));
    }
    if (open_callback != nullptr)
    {
        open_callback(open_user_data, static_cast<uint32_t>(WebExitReasonHost::WindowClosed), "http://localhost/");
    }
}

void SystemBrowser::OpenExternalWebPage(const char * external_url_utf8, void * user_data, OpenWebPageFn callback) const
{
    const std::string url = external_url_utf8 != nullptr ? external_url_utf8 : "";
    if (IsWebUrl(url))
    {
        m_open(url, false, std::string());
    }
    if (callback != nullptr)
    {
        callback(user_data, static_cast<uint32_t>(WebExitReasonHost::WindowClosed), url.c_str());
    }
}
