#include "nxdb_http.h"
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#else
#include <dlfcn.h>
#endif

namespace Nxdb
{
namespace
{
constexpr const char * kUserAgent = "NXEmu-NXDB/1";
constexpr int kConnectTimeoutMs = 10000;
constexpr int kReceiveTimeoutMs = 30000;

std::mutex g_transportMutex;
HttpTransport g_transport;

HttpResponse ReadLocalFile(const std::string & url, const HttpSink & sink)
{
    HttpResponse response;
    std::string path = url.substr(7);
#ifdef _WIN32
    if (path.size() > 2 && path[0] == '/' && path[2] == ':')
    {
        path.erase(0, 1); // file:///C:/...
    }
    std::wstring wide(path.size() + 1, L'\0');
    wide.resize(MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), static_cast<int>(wide.size())) - 1);
    FILE * file = _wfopen(wide.c_str(), L"rb");
#else
    FILE * file = std::fopen(path.c_str(), "rb");
#endif
    if (file == nullptr)
    {
        response.status = 404;
        return response;
    }
    response.status = 200;
    std::vector<uint8_t> buffer(1 << 16);
    for (size_t read; (read = std::fread(buffer.data(), 1, buffer.size(), file)) > 0;)
    {
        if (!sink(buffer.data(), read))
        {
            response.status = 0;
            response.error = "cancelled";
            break;
        }
    }
    std::fclose(file);
    return response;
}

#ifdef _WIN32
std::wstring Widen(const std::string & text)
{
    std::wstring wide(text.size() + 1, L'\0');
    wide.resize(MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), static_cast<int>(wide.size())) - 1);
    return wide;
}

std::string WinError(const char * what)
{
    return std::string(what) + " failed (" + std::to_string(GetLastError()) + ")";
}

struct InternetHandle
{
    HINTERNET handle = nullptr;
    ~InternetHandle()
    {
        if (handle != nullptr)
        {
            WinHttpCloseHandle(handle);
        }
    }
};

HttpResponse PlatformGet(const std::string & url, const std::string & ifNoneMatch, const HttpSink & sink)
{
    HttpResponse response;
    const std::wstring wideUrl = Widen(url);
    URL_COMPONENTS parts = {};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wideUrl.c_str(), 0, 0, &parts))
    {
        response.error = "invalid URL";
        return response;
    }
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);

    InternetHandle session, connection, request;
    session.handle = WinHttpOpen(Widen(kUserAgent).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session.handle == nullptr)
    {
        response.error = WinError("WinHttpOpen");
        return response;
    }
    WinHttpSetTimeouts(session.handle, kConnectTimeoutMs, kConnectTimeoutMs, kReceiveTimeoutMs, kReceiveTimeoutMs);
    connection.handle = WinHttpConnect(session.handle, host.c_str(), parts.nPort, 0);
    const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    request.handle = connection.handle == nullptr ? nullptr : WinHttpOpenRequest(connection.handle, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
    if (request.handle == nullptr)
    {
        response.error = WinError("WinHttpOpenRequest");
        return response;
    }
    std::wstring headers;
    if (!ifNoneMatch.empty())
    {
        headers = L"If-None-Match: " + Widen(ifNoneMatch) + L"\r\n";
    }
    if (!WinHttpSendRequest(request.handle, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(), static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.handle, nullptr))
    {
        response.error = WinError("HTTP request");
        return response;
    }
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    wchar_t etag[256] = {};
    size = sizeof(etag);
    if (WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX, etag, &size, WINHTTP_NO_HEADER_INDEX))
    {
        for (const wchar_t * c = etag; *c != 0; c++)
        {
            response.etag.push_back(*c < 128 ? static_cast<char>(*c) : '?');
        }
    }
    response.status = static_cast<int>(status);
    if (status != 200)
    {
        return response;
    }
    std::vector<uint8_t> buffer(1 << 16);
    for (;;)
    {
        DWORD read = 0;
        if (!WinHttpReadData(request.handle, buffer.data(), static_cast<DWORD>(buffer.size()), &read))
        {
            response.status = 0;
            response.error = WinError("WinHttpReadData");
            break;
        }
        if (read == 0)
        {
            break;
        }
        if (!sink(buffer.data(), read))
        {
            response.status = 0;
            response.error = "cancelled";
            break;
        }
    }
    return response;
}
#elif defined(__ANDROID__)
HttpResponse PlatformGet(const std::string &, const std::string &, const HttpSink &)
{
    HttpResponse response;
    response.error = "no HTTP transport";
    return response;
}
#else
// libcurl's ABI is stable: the few options used here have kept their values since 7.x.
struct Curl
{
    using Easy = void *;
    Easy (*init)() = nullptr;
    int (*setopt)(Easy, int, ...) = nullptr;
    int (*perform)(Easy) = nullptr;
    int (*getinfo)(Easy, int, ...) = nullptr;
    void (*cleanup)(Easy) = nullptr;
    void * (*slistAppend)(void *, const char *) = nullptr;
    void (*slistFree)(void *) = nullptr;
    const char * (*strerror)(int) = nullptr;

    static const Curl * Get()
    {
        static const Curl curl = [] {
            Curl c;
            const char * names[] = {
#ifdef __APPLE__
                "/usr/lib/libcurl.4.dylib", "libcurl.4.dylib", "libcurl.dylib",
#else
                "libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so",
#endif
            };
            void * library = nullptr;
            for (const char * name : names)
            {
                if ((library = dlopen(name, RTLD_NOW | RTLD_LOCAL)) != nullptr)
                {
                    break;
                }
            }
            if (library == nullptr)
            {
                return c;
            }
            c.init = reinterpret_cast<Easy (*)()>(dlsym(library, "curl_easy_init"));
            c.setopt = reinterpret_cast<int (*)(Easy, int, ...)>(dlsym(library, "curl_easy_setopt"));
            c.perform = reinterpret_cast<int (*)(Easy)>(dlsym(library, "curl_easy_perform"));
            c.getinfo = reinterpret_cast<int (*)(Easy, int, ...)>(dlsym(library, "curl_easy_getinfo"));
            c.cleanup = reinterpret_cast<void (*)(Easy)>(dlsym(library, "curl_easy_cleanup"));
            c.slistAppend = reinterpret_cast<void * (*)(void *, const char *)>(dlsym(library, "curl_slist_append"));
            c.slistFree = reinterpret_cast<void (*)(void *)>(dlsym(library, "curl_slist_free_all"));
            c.strerror = reinterpret_cast<const char * (*)(int)>(dlsym(library, "curl_easy_strerror"));
            return c;
        }();
        return curl.init && curl.setopt && curl.perform && curl.getinfo && curl.cleanup && curl.slistAppend && curl.slistFree && curl.strerror ? &curl : nullptr;
    }
};

enum : int
{
    kOptWriteData = 10001,
    kOptUrl = 10002,
    kOptUserAgent = 10018,
    kOptHttpHeader = 10023,
    kOptHeaderData = 10029,
    kOptWriteFunction = 20011,
    kOptHeaderFunction = 20079,
    kOptLowSpeedLimit = 19,
    kOptLowSpeedTime = 20,
    kOptFollowLocation = 52,
    kOptConnectTimeout = 78,
    kOptNoSignal = 99,
    kInfoResponseCode = 0x200002,
};

struct Transfer
{
    const HttpSink * sink;
    HttpResponse * response;
    bool cancelled = false;
};

size_t OnBody(char * data, size_t size, size_t count, void * user)
{
    Transfer & transfer = *static_cast<Transfer *>(user);
    if (!(*transfer.sink)(reinterpret_cast<const uint8_t *>(data), size * count))
    {
        transfer.cancelled = true;
        return 0;
    }
    return size * count;
}

size_t OnHeader(char * data, size_t size, size_t count, void * user)
{
    Transfer & transfer = *static_cast<Transfer *>(user);
    std::string line(data, size * count);
    if (line.size() > 5 && (line.compare(0, 5, "etag:") == 0 || line.compare(0, 5, "ETag:") == 0 || line.compare(0, 5, "Etag:") == 0))
    {
        std::string value = line.substr(5);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        {
            value.erase(0, 1);
        }
        while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' '))
        {
            value.pop_back();
        }
        transfer.response->etag = value;
    }
    else if (line.compare(0, 5, "HTTP/") == 0)
    {
        transfer.response->etag.clear(); // a redirect's headers come first
    }
    return size * count;
}

HttpResponse PlatformGet(const std::string & url, const std::string & ifNoneMatch, const HttpSink & sink)
{
    HttpResponse response;
    const Curl * curl = Curl::Get();
    if (curl == nullptr)
    {
        response.error = "libcurl not found";
        return response;
    }
    Curl::Easy easy = curl->init();
    if (easy == nullptr)
    {
        response.error = "curl_easy_init failed";
        return response;
    }
    // Only a 200 body reaches the sink: anything else is collected and dropped.
    bool ok = true;
    long code = 0;
    HttpSink filtered = [&](const uint8_t * data, size_t size) {
        if (code == 0)
        {
            curl->getinfo(easy, kInfoResponseCode, &code);
        }
        return code != 200 || sink(data, size);
    };
    Transfer transfer{&filtered, &response};
    void * headers = nullptr;
    if (!ifNoneMatch.empty())
    {
        headers = curl->slistAppend(headers, ("If-None-Match: " + ifNoneMatch).c_str());
    }
    curl->setopt(easy, kOptUrl, url.c_str());
    curl->setopt(easy, kOptUserAgent, kUserAgent);
    curl->setopt(easy, kOptFollowLocation, 1L);
    curl->setopt(easy, kOptNoSignal, 1L);
    curl->setopt(easy, kOptConnectTimeout, static_cast<long>(kConnectTimeoutMs / 1000));
    curl->setopt(easy, kOptLowSpeedLimit, 1L);
    curl->setopt(easy, kOptLowSpeedTime, static_cast<long>(kReceiveTimeoutMs / 1000));
    curl->setopt(easy, kOptWriteFunction, &OnBody);
    curl->setopt(easy, kOptWriteData, &transfer);
    curl->setopt(easy, kOptHeaderFunction, &OnHeader);
    curl->setopt(easy, kOptHeaderData, &transfer);
    if (headers != nullptr)
    {
        curl->setopt(easy, kOptHttpHeader, headers);
    }
    const int result = curl->perform(easy);
    code = 0;
    curl->getinfo(easy, kInfoResponseCode, &code);
    if (result != 0)
    {
        ok = false;
        response.error = transfer.cancelled ? "cancelled" : curl->strerror(result);
    }
    if (headers != nullptr)
    {
        curl->slistFree(headers);
    }
    curl->cleanup(easy);
    response.status = ok ? static_cast<int>(code) : 0;
    return response;
}
#endif
}

void SetHttpTransport(HttpTransport transport)
{
    std::lock_guard lock(g_transportMutex);
    g_transport = std::move(transport);
}

HttpResponse HttpGet(const std::string & url, const std::string & ifNoneMatch, const HttpSink & sink)
{
    if (url.compare(0, 7, "file://") == 0)
    {
        return ReadLocalFile(url, sink);
    }
    HttpTransport transport;
    {
        std::lock_guard lock(g_transportMutex);
        transport = g_transport;
    }
    return transport ? transport(url, ifNoneMatch, sink) : PlatformGet(url, ifNoneMatch, sink);
}
}
