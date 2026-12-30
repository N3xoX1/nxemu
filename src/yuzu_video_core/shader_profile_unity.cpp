// SPDX-License-Identifier: GPL-3.0-or-later
#include "yuzu_video_core/shader_profile_unity.h"
#include "yuzu_video_core/shader_profile_lzma.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace VideoCommon::ShaderProfile::Unity
{
namespace
{
constexpr std::string_view BundleMagic{"UnityFS\0", 8};

void Check(bool valid, const char * message)
{
    if (!valid) throw std::runtime_error(message);
}
// Bundles are big-endian.
struct Reader
{
    std::string_view data;
    size_t at{};
    uint64_t Get(size_t size)
    {
        Check(at <= data.size() && size <= data.size() - at, "Truncated Unity bundle");
        uint64_t value{};
        for (size_t i = 0; i < size; ++i) value = value << 8 | static_cast<uint8_t>(data[at++]);
        return value;
    }
    void SkipText()
    {
        const size_t end = data.find('\0', at);
        Check(end != std::string_view::npos, "Truncated Unity bundle");
        at = end + 1;
    }
    void Align(size_t to) { at = (at + to - 1) / to * to; }
};
constexpr uint32_t CompressionMask = 0x3f;
std::string Unpack(std::string bytes, uint64_t size, uint32_t flags)
{
    Check(size <= MaxDecodedResource, "Unity block size");
    switch (flags & CompressionMask)
    {
    case 0: Check(bytes.size() == size, "Unity block size"); return bytes;
    case 1: return DecodeLzma(bytes, static_cast<size_t>(size));
    case 2:
    case 3: return DecodeLz4(bytes, static_cast<size_t>(size));
    default: throw std::runtime_error("Unknown Unity block compression");
    }
}
// A serialized file's header (big-endian): format 17 to 22, its sizes adding up.
bool IsSerialized(std::string_view head, uint64_t size)
{
    if (size < 48 || head.size() < 48) return false;
    const auto get = [&](size_t at, size_t n) { return Reader{head, at}.Get(n); };
    const uint64_t version = get(8, 4);
    if (version < 17 || version > 22) return false;
    const uint64_t metadata = get(version >= 22 ? 20 : 0, 4), file = version >= 22 ? get(24, 8) : get(4, 4), data = version >= 22 ? get(32, 8) : get(12, 4);
    return file == size && metadata > 0 && metadata < file && data <= file;
}
} // namespace

bool IsBundle(std::string_view data) { return data.starts_with(BundleMagic); }

void BundleFiles(uint64_t size, const Read & read, const std::function<void(std::string_view)> & file)
{
    const std::string head = read(0, std::min<uint64_t>(size, 4096));
    Reader r{head, BundleMagic.size()};
    const uint64_t format = r.Get(4);
    r.SkipText();
    r.SkipText();
    r.Get(8);
    const uint64_t packed = r.Get(4), unpacked = r.Get(4), flags = r.Get(4);
    if (format >= 7) r.Align(16);
    uint64_t at = r.at;
    Check(packed <= size && unpacked <= MaxDecodedResource, "Unity bundle directory size");
    const bool at_end = (flags & 0x80) != 0;
    const std::string directory = Unpack(read(at_end ? size - packed : at, packed), unpacked, static_cast<uint32_t>(flags));
    if (!at_end) at += packed;
    if (flags & 0x200) at = (at + 15) & ~uint64_t{15};

    struct Block
    {
        uint64_t start, size, stored_at, stored;
        uint32_t flags;
    };
    std::vector<Block> blocks;
    Reader d{directory, 16};
    uint64_t start{};
    for (uint64_t count = d.Get(4); count; --count)
    {
        const uint64_t plain = d.Get(4), stored = d.Get(4);
        const uint32_t block_flags = static_cast<uint32_t>(d.Get(2));
        Check(at <= size && stored <= size - at, "Unity block bounds");
        blocks.push_back({start, plain, at, stored, block_flags});
        start += plain;
        at += stored;
    }
    // Files share blocks: the last one unpacked is kept.
    size_t kept = blocks.size();
    std::string block;
    const auto bytes = [&](uint64_t from, uint64_t length) {
        Check(length <= MaxDecodedResource && from <= start && length <= start - from, "Unity file bounds");
        std::string result;
        result.reserve(static_cast<size_t>(length));
        size_t i = static_cast<size_t>(std::upper_bound(blocks.begin(), blocks.end(), from, [](uint64_t n, const Block & b) { return n < b.start; }) - blocks.begin()) - 1;
        for (; length; ++i)
        {
            const uint64_t within = from - blocks[i].start, take = std::min(length, blocks[i].size - within);
            const bool plain = (blocks[i].flags & CompressionMask) == 0;
            // A block stored as it is can be larger than what is read at once.
            if (plain)
            {
                Check(blocks[i].stored == blocks[i].size, "Unity block size");
                result += read(blocks[i].stored_at + within, take);
            }
            else if (i != kept)
            {
                block = Unpack(read(blocks[i].stored_at, blocks[i].stored), blocks[i].size, blocks[i].flags);
                kept = i;
            }
            if (!plain) result.append(block, static_cast<size_t>(within), static_cast<size_t>(take));
            from += take;
            length -= take;
        }
        return result;
    };
    for (uint64_t count = d.Get(4); count; --count)
    {
        const uint64_t offset = d.Get(8), length = d.Get(8);
        d.Get(4);
        d.SkipText();
        if (length < 48 || !IsSerialized(bytes(offset, 48), length)) continue;
        // A large file is read in overlapping pieces; a Shader object is far smaller than the overlap.
        constexpr uint64_t Piece = 256 * 1024 * 1024, Overlap = 32 * 1024 * 1024;
        for (uint64_t from = 0; from < length; from += Piece) file(bytes(offset + from, std::min(Piece + Overlap, length - from)));
    }
}

uint64_t ShaderSegments(std::string_view data, const std::function<void(std::string_view)> & decoded)
{
    // Shader object: platforms, then offsets, compressed and decompressed lengths of each
    // platform's segments (one per platform before Unity 2019.3), then the compressed bytes.
    constexpr uint32_t MaxPlatforms = 8, MaxPlatform = 64, MaxSegments = 65536;
    uint64_t total{};
    const size_t words = data.size() / 4;
    const auto word = [&](size_t at) {
        uint32_t value;
        std::memcpy(&value, data.data() + at * 4, 4);
        return value;
    };
    struct Segment
    {
        uint32_t offset, stored, size;
    };
    std::vector<Segment> segments;
    // The word after the tables, or 0 when they are not ones.
    const auto tables = [&](size_t at, uint32_t platforms, bool lists) -> size_t {
        segments.clear();
        std::vector<uint32_t> counts;
        for (int table = 0; table < 3; ++table)
        {
            if (at >= words || word(at++) != platforms) return 0;
            size_t segment = 0;
            for (uint32_t i = 0; i < platforms; ++i)
            {
                uint32_t count = 1;
                if (lists)
                {
                    if (at >= words) return 0;
                    count = word(at++);
                    if (count > MaxSegments) return 0;
                    if (table == 0) counts.push_back(count);
                    else if (counts[i] != count) return 0;
                }
                if (count > words - at) return 0;
                for (uint32_t j = 0; j < count; ++j, ++segment)
                {
                    const uint32_t value = word(at++);
                    if (table == 0) segments.push_back({value, 0, 0});
                    else (table == 1 ? segments[segment].stored : segments[segment].size) = value;
                }
            }
        }
        if (segments.empty() || at >= words) return 0;
        const uint32_t blob = word(at++);
        if (blob == 0 || blob > data.size() - at * 4) return 0;
        for (const Segment & s : segments)
            if (s.offset > blob || s.stored > blob - s.offset || s.stored == 0 || s.size < 4 || s.size > MaxDecodedResource) return 0;
        return at;
    };
    for (size_t at = 0; at + 8 < words; ++at)
    {
        const uint32_t platforms = word(at);
        if (platforms == 0 || platforms > MaxPlatforms || at + 1 + platforms >= words || word(at + 1 + platforms) != platforms) continue;
        bool named = true;
        for (uint32_t i = 0; i < platforms; ++i) named &= word(at + 1 + i) < MaxPlatform;
        if (!named) continue;
        size_t blob = tables(at + 1 + platforms, platforms, true);
        if (!blob) blob = tables(at + 1 + platforms, platforms, false);
        if (!blob) continue;
        try
        {
            for (const Segment & s : segments)
            {
                const std::string bytes = DecodeLz4(data.substr(blob * 4 + s.offset, s.stored), s.size);
                total += bytes.size();
                decoded(bytes);
            }
        }
        catch (const std::exception &)
        {
            continue; // the words only looked like the tables
        }
        at = blob + word(blob - 1) / 4 - 1;
    }
    return total;
}
} // namespace VideoCommon::ShaderProfile::Unity
