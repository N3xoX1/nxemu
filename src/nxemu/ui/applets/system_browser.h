#pragma once
#include <functional>
#include <nxemu-module-spec/operating_system.h>
#include <string>

// Stands in for the console's web applet when there is no firmware: a game's web links and offline pages open in
// the user's own browser and the game carries on at once.
class SystemBrowser final :
    public IWebBrowserApplet
{
public:
    // Opens a web address, or an offline page's HTML file when file is true, with the arguments the game put after
    // its '?'. Called on a guest core: it hands the page to the host's interface thread rather than wait for a browser.
    using Open = std::function<void(const std::string & target, bool file, const std::string & pageArguments)>;

    explicit SystemBrowser(Open open);

    void Close() override;
    void OpenLocalWebPage(const char * local_url_utf8, void * extract_user_data, ExtractRomFsFn extract_romfs, void * open_user_data, OpenWebPageFn open_callback) const override;
    void OpenExternalWebPage(const char * external_url_utf8, void * user_data, OpenWebPageFn callback) const override;

private:
    const Open m_open;
};
