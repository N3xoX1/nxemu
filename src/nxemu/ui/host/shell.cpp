#include "shell.h"
#include <SDL3/SDL.h>
#include <cctype>
#include <memory>

namespace
{

// A file:// URL for a local path, its special characters escaped.
std::string FileUrl(const std::string & utf8Path)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string url = utf8Path.front() == '/' ? "file://" : "file:///";
    for (const char character : utf8Path)
    {
        const unsigned char byte = static_cast<unsigned char>(character);
        if (std::isalnum(byte) || byte == '/' || byte == ':' || byte == '-' || byte == '_' || byte == '.' || byte == '~')
        {
            url += character;
        }
        else if (byte == '\\')
        {
            url += '/';
        }
        else
        {
            url += '%';
            url += hex[byte >> 4];
            url += hex[byte & 0xf];
        }
    }
    return url;
}

struct Launch
{
    std::string target;
    bool file;
};

void SDLCALL LaunchOnMainThread(void * user_data)
{
    const std::unique_ptr<Launch> launch(static_cast<Launch *>(user_data));
    if (launch->file)
    {
        OpenFile(launch->target);
    }
    else
    {
        OpenUrl(launch->target);
    }
}

} // namespace

bool OpenUrl(const std::string & url)
{
    return !url.empty() && SDL_OpenURL(url.c_str());
}

bool OpenDirectory(const std::string & utf8Path)
{
    return !utf8Path.empty() && OpenUrl(FileUrl(utf8Path));
}

bool OpenFile(const std::string & utf8Path)
{
    return !utf8Path.empty() && OpenUrl(FileUrl(utf8Path));
}

void QueueOpen(const std::string & target, bool file)
{
    // SDL opens URLs from the main thread only.
    std::unique_ptr<Launch> launch = std::make_unique<Launch>(Launch{target, file});
    if (SDL_RunOnMainThread(LaunchOnMainThread, launch.get(), false))
    {
        launch.release();
    }
}
