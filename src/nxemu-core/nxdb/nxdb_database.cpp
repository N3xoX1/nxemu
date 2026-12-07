#include "nxdb_database.h"
#include <cstring>
#include <stdexcept>

namespace Nxdb
{
namespace
{
constexpr size_t kHeaderSize = 32; // magic, abi, reserved, revision, games, strings off/size, records off/size
constexpr size_t kIndexSize = 16;  // title id, record offset, record size

class Cursor
{
public:
    Cursor(std::span<const uint8_t> data, size_t at, size_t end, std::span<const uint8_t> strings) :
        m_data(data), m_at(at), m_end(end), m_strings(strings)
    {
    }

    template <typename T>
    T Take()
    {
        Need(sizeof(T));
        T value;
        std::memcpy(&value, m_data.data() + m_at, sizeof(T)); // the file is little-endian, like every NXEmu host
        m_at += sizeof(T);
        return value;
    }

    template <size_t N>
    void Raw(std::array<uint8_t, N> & out)
    {
        Need(N);
        std::memcpy(out.data(), m_data.data() + m_at, N);
        m_at += N;
    }

    std::string Text()
    {
        const uint32_t ref = Take<uint32_t>();
        if (size_t(ref) + 2 > m_strings.size())
        {
            throw std::runtime_error("string out of range");
        }
        const uint16_t length = static_cast<uint16_t>(m_strings[ref] | (m_strings[ref + 1] << 8));
        if (size_t(ref) + 2 + length > m_strings.size())
        {
            throw std::runtime_error("string out of range");
        }
        return std::string(reinterpret_cast<const char *>(m_strings.data()) + ref + 2, length);
    }

    std::vector<std::string> Texts()
    {
        std::vector<std::string> values(Take<uint8_t>());
        for (std::string & value : values)
        {
            value = Text();
        }
        return values;
    }

    std::vector<Build> Builds()
    {
        std::vector<Build> builds(Take<uint8_t>());
        for (Build & build : builds)
        {
            Raw(build.id);
            build.version = Text();
        }
        return builds;
    }

    Kind TakeKind()
    {
        const uint8_t kind = Take<uint8_t>();
        if (kind > uint8_t(Kind::Translation))
        {
            throw std::runtime_error("unknown kind");
        }
        return Kind(kind);
    }

    RemoteFile File()
    {
        RemoteFile file;
        file.url = Text();
        Raw(file.sha256);
        file.size = Take<uint32_t>();
        return file;
    }

    bool AtEnd() const { return m_at == m_end; }

private:
    void Need(size_t size) const
    {
        if (m_at + size > m_end)
        {
            throw std::runtime_error("record truncated");
        }
    }

    std::span<const uint8_t> m_data;
    size_t m_at, m_end;
    std::span<const uint8_t> m_strings;
};

template <typename T>
T Read(std::span<const uint8_t> data, size_t at)
{
    T value;
    std::memcpy(&value, data.data() + at, sizeof(T));
    return value;
}
}

bool Database::Load(std::span<const uint8_t> data, std::string & error)
{
    m_games.clear();
    m_revision = 0;
    if (data.size() < kHeaderSize || std::memcmp(data.data(), "NXDB", 4) != 0)
    {
        error = "not an NXDB file";
        return false;
    }
    if (Read<uint16_t>(data, 4) != Abi)
    {
        error = "NXDB format " + std::to_string(Read<uint16_t>(data, 4)) + " is not supported by this version";
        return false;
    }
    const uint32_t revision = Read<uint32_t>(data, 8), count = Read<uint32_t>(data, 12);
    const uint64_t stringsOff = Read<uint32_t>(data, 16), stringsSize = Read<uint32_t>(data, 20);
    const uint64_t recordsOff = Read<uint32_t>(data, 24), recordsSize = Read<uint32_t>(data, 28);
    if (kHeaderSize + uint64_t(count) * kIndexSize > stringsOff || stringsOff + stringsSize > recordsOff || recordsOff + recordsSize != data.size())
    {
        error = "NXDB file truncated";
        return false;
    }
    const std::span<const uint8_t> strings = data.subspan(stringsOff, stringsSize);
    try
    {
        uint64_t previous = 0;
        for (uint32_t i = 0; i < count; i++)
        {
            const size_t entry = kHeaderSize + size_t(i) * kIndexSize;
            const uint64_t title = Read<uint64_t>(data, entry);
            const uint64_t offset = Read<uint32_t>(data, entry + 8), size = Read<uint32_t>(data, entry + 12);
            if ((i > 0 && title <= previous) || offset + size > recordsSize)
            {
                throw std::runtime_error("index not sorted or out of range");
            }
            previous = title;
            Cursor c(data, recordsOff + offset, recordsOff + offset + size, strings);
            Game game;
            game.title = title;
            game.name = c.Text();
            game.mods.resize(c.Take<uint8_t>());
            game.shaders.resize(c.Take<uint8_t>());
            game.external.resize(c.Take<uint8_t>());
            for (Mod & mod : game.mods)
            {
                mod.name = c.Text();
                mod.kind = c.TakeKind();
                const uint8_t flags = c.Take<uint8_t>(); // bit 0 on by default, bit 1 a fix
                mod.enabledByDefault = (flags & 1) != 0;
                mod.fix = (flags & 2) != 0;
                c.Raw(mod.payload);
                mod.payloadSize = c.Take<uint32_t>();
                mod.description = c.Text();
                mod.license = c.Text();
                mod.author = c.Text();
                mod.builds = c.Builds();
                mod.params.resize(c.Take<uint8_t>());
                for (Param & param : mod.params)
                {
                    param.name = c.Text();
                    param.defaultValue = c.Text();
                    param.live = c.Take<uint8_t>() != 0;
                    param.values.resize(c.Take<uint8_t>());
                    for (std::string & value : param.values)
                    {
                        value = c.Text();
                    }
                }
                mod.tags = c.Texts();
                mod.languages = c.Texts();
            }
            for (ShaderPack & pack : game.shaders)
            {
                pack.versions = c.Texts();
                c.Raw(pack.context);
                pack.nxshader = c.File();
                pack.recipes = c.File();
            }
            for (External & ex : game.external)
            {
                ex.name = c.Text();
                ex.kind = c.TakeKind();
                ex.url = c.Text();
                c.Raw(ex.sha256);
                ex.size = c.Take<uint64_t>();
                ex.root = c.Text();
                ex.homepage = c.Text();
                ex.description = c.Text();
                ex.author = c.Text();
                ex.license = c.Text();
                ex.languages = c.Texts();
                ex.versions = c.Texts();
                ex.tags = c.Texts();
                ex.builds = c.Builds();
                ex.files.resize(c.Take<uint8_t>());
                for (ExternalFile & file : ex.files)
                {
                    file.path = c.Text();
                    file.url = c.Text();
                    c.Raw(file.sha256);
                    file.size = c.Take<uint64_t>();
                }
            }
            if (!c.AtEnd())
            {
                throw std::runtime_error("record size mismatch");
            }
            m_games.emplace(title, std::move(game));
        }
    }
    catch (const std::exception & e)
    {
        m_games.clear();
        error = std::string("NXDB file invalid: ") + e.what();
        return false;
    }
    m_revision = revision;
    return true;
}

const Game * Database::Find(uint64_t title) const
{
    const auto it = m_games.find(title);
    return it == m_games.end() ? nullptr : &it->second;
}

std::string ToHex(std::span<const uint8_t> bytes)
{
    static const char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (uint8_t b : bytes)
    {
        text.push_back(digits[b >> 4]);
        text.push_back(digits[b & 15]);
    }
    return text;
}

bool FromHex(const std::string & text, std::span<uint8_t> out)
{
    if (text.size() != out.size() * 2)
    {
        return false;
    }
    auto nibble = [](char c) -> int {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    for (size_t i = 0; i < out.size(); i++)
    {
        const int high = nibble(text[2 * i]), low = nibble(text[2 * i + 1]);
        if (high < 0 || low < 0)
        {
            return false;
        }
        out[i] = static_cast<uint8_t>(high << 4 | low);
    }
    return true;
}
}
