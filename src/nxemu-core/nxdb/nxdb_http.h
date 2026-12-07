#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

// HTTP GET for NXDB, the same call on every platform: WinHTTP on Windows, the system libcurl on Linux and macOS
// (loaded when first used), a transport set by the frontend on Android. file:// URLs read a local file (tests, mirrors).
namespace Nxdb
{
struct HttpResponse
{
    int status = 0;     // 200, 304...; 0 when the request failed (error says why)
    std::string etag;   // the response's ETag, for the next If-None-Match
    std::string error;
};

// Receives the body in pieces; returning false stops the transfer.
using HttpSink = std::function<bool(const uint8_t * data, size_t size)>;
using HttpTransport = std::function<HttpResponse(const std::string & url, const std::string & ifNoneMatch, const HttpSink & sink)>;

// Replaces the platform transport (Android, tests).
void SetHttpTransport(HttpTransport transport);

HttpResponse HttpGet(const std::string & url, const std::string & ifNoneMatch, const HttpSink & sink);
}
