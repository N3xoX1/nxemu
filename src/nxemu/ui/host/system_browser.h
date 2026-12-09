#pragma once
#include <nxemu-module-spec/operating_system.h>

// Stands in for the console's web applet when there is no firmware: a game's web links and offline pages open in
// the user's own browser and the game carries on at once.
class SystemBrowser final :
    public IWebBrowserApplet
{
public:
    void Close() override;
    void OpenLocalWebPage(const char * local_url_utf8, void * extract_user_data, ExtractRomFsFn extract_romfs, void * open_user_data, OpenWebPageFn open_callback) const override;
    void OpenExternalWebPage(const char * external_url_utf8, void * user_data, OpenWebPageFn callback) const override;
};
