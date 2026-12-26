// SPDX-License-Identifier: GPL-2.0-or-later
// Bounded reads of the numbers, names and deflate streams the readers of game files share.
#pragma once
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <zlib.h>

namespace VideoCommon::ShaderProfile
{
// Bytes that are not what their format promises.
struct BadData : std::runtime_error
{
    using std::runtime_error::runtime_error;
};
inline std::string_view Sub(std::string_view data, uint64_t offset, uint64_t size)
{
    if (offset > data.size() || size > data.size() - offset) throw BadData("range past the end");
    return data.substr(static_cast<size_t>(offset), static_cast<size_t>(size));
}
template <typename T>
T Load(std::string_view data, uint64_t offset)
{
    T value;
    std::memcpy(&value, Sub(data, offset, sizeof(T)).data(), sizeof(T));
    return value;
}
// Numbers of 1 to 8 bytes, in either order.
inline uint64_t LoadLittle(std::string_view data, uint64_t offset, size_t size)
{
    uint64_t value{};
    const std::string_view bytes = Sub(data, offset, size);
    for (size_t i = size; i--;) value = value << 8 | static_cast<uint8_t>(bytes[i]);
    return value;
}
inline uint64_t LoadBig(std::string_view data, uint64_t offset, size_t size)
{
    uint64_t value{};
    for (const char byte : Sub(data, offset, size)) value = value << 8 | static_cast<uint8_t>(byte);
    return value;
}
// Reads a table one field after the other.
struct Cursor
{
    std::string_view data;
    uint64_t at{};
    template <typename T>
    T Next()
    {
        const T value = Load<T>(data, at);
        at += sizeof(T);
        return value;
    }
    std::string_view Bytes(uint64_t size)
    {
        const std::string_view bytes = Sub(data, at, size);
        at += size;
        return bytes;
    }
    // An array of `size` bytes an entry, after its uint32_t count.
    std::string_view Array(size_t size) { return Bytes(uint64_t{Next<uint32_t>()} * size); }
};
inline std::string LowerCase(std::string_view text)
{
    std::string lower(text);
    for (char & c : lower)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return lower;
}
struct Inflater
{
    static constexpr size_t MaxStream = 256 * 1024 * 1024;
    static constexpr int Raw = -15, Zlib = 15, ZlibOrGzip = 47; // window_bits
    z_stream stream{};
    std::string buffer; // kept between streams: most tries fail, and few outputs are large
    bool ready = inflateInit(&stream) == Z_OK;
    Inflater() = default;
    Inflater(const Inflater &) = delete;
    Inflater & operator=(const Inflater &) = delete;
    ~Inflater()
    {
        if (ready) inflateEnd(&stream);
    }
    // One stream from the start of `data`; its size in `used`. False unless it ends.
    bool Run(std::string_view data, std::string & out, size_t & used, int window_bits = Zlib)
    {
        if (!ready || inflateReset2(&stream, window_bits) != Z_OK) return false;
        if (buffer.empty()) buffer.resize(256 * 1024);
        stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.data()));
        stream.avail_in = static_cast<uInt>(std::min<size_t>(data.size(), MaxStream));
        size_t produced = 0;
        for (;;)
        {
            stream.next_out = reinterpret_cast<Bytef *>(buffer.data() + produced);
            stream.avail_out = static_cast<uInt>(buffer.size() - produced);
            const int status = inflate(&stream, Z_NO_FLUSH);
            produced = buffer.size() - stream.avail_out;
            if (status == Z_STREAM_END)
            {
                out.assign(buffer, 0, produced);
                used = static_cast<size_t>(stream.next_in - reinterpret_cast<const Bytef *>(data.data()));
                return true;
            }
            if (status != Z_OK && status != Z_BUF_ERROR) return false;
            if (stream.avail_out != 0) return false; // input ran out first
            if (buffer.size() >= MaxStream) return false;
            buffer.resize(std::min(buffer.size() * 2, MaxStream));
        }
    }
};
} // namespace VideoCommon::ShaderProfile
