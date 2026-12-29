// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/shader_profile_compact.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_container.h"
#include "yuzu_video_core/shader_profile_export.h"
#include "yuzu_video_core/shader_profile_hash.h"
#include "yuzu_video_core/shader_profile_metrics.h"
#include "yuzu_video_core/shader_profile_resources.h"
#include "yuzu_video_core/shader_profile_validation.h"
#include "yuzu_video_core/shader_profile_context.h"
#include "yuzu_video_core/shader_profile_nx.h"
#include "yuzu_video_core/shader_profile_guest_state.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <exception>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <system_error>
#include <thread>
#include <set>
#include <span>
#include <tuple>
#include <utility>

namespace VideoCommon::ShaderProfile
{
namespace
{
void Check(bool b, const char * reason)
{
    if (!b) throw std::runtime_error(reason);
}
void Allowed(const JsonValue & value, std::initializer_list<const char *> fields)
{
    Check(value.isObject(), "Expected compact metadata object");
    for (const std::string & field : value.GetMemberNames())
        Check(std::find(fields.begin(), fields.end(), field) != fields.end(), "Unknown compact metadata field");
}
std::string Hash(std::string_view bytes, Timing::Metrics * timings)
{
    return Timing::Measure(timings, Timing::Phase::ResourceVerification, [&] { return ResourceSha256(bytes); });
}
uint64_t Number(const JsonValue & n)
{
    if (n.isString())
    {
        const std::string s = n.asString();
        Check(!s.empty() && s.size() <= 20 && s.find_first_not_of("0123456789") == std::string::npos, "Invalid compact integer");
        return std::stoull(s);
    }
    Check(n.Type() == JsonValueType::UnsignedInt || (n.Type() == JsonValueType::Int && n.asInt64() >= 0), "Expected compact integer");
    return n.asUInt64();
}
int HexDigit(char c)
{
    return c <= '9' ? c - '0' : c - 'a' + 10;
}
struct Writer
{
    std::string bytes;
    void Fixed(uint64_t n, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
            bytes += static_cast<char>(n >> (i * 8));
    }
    void Var(uint64_t n)
    {
        while (n >= 128)
        {
            bytes += static_cast<char>((n & 127) | 128);
            n >>= 7;
        }
        bytes += static_cast<char>(n);
    }
    void Words(std::span<const uint32_t> words)
    {
        for (uint32_t word : words)
            Fixed(word, 4);
    }
    void Text(std::string_view s)
    {
        Var(s.size());
        bytes += s;
    }
    void Hash(const std::string & h)
    {
        Check(h.size() == 64 && h.find_first_not_of("0123456789abcdef") == std::string::npos, "Invalid compact SHA-256");
        for (size_t i = 0; i < 64; i += 2)
            bytes += static_cast<char>((HexDigit(h[i]) << 4) | HexDigit(h[i + 1]));
    }
};
struct Reader
{
    std::string_view data;
    size_t pos{};
    std::string_view Take(size_t n)
    {
        Check(pos <= data.size() && n <= data.size() - pos, "Truncated compact table");
        const std::string_view result = data.substr(pos, n);
        pos += n;
        return result;
    }
    uint64_t Fixed(size_t n)
    {
        const std::string_view b = Take(n);
        uint64_t v{};
        for (size_t i = 0; i < n; ++i)
            v |= uint64_t{static_cast<unsigned char>(b[i])} << (i * 8);
        return v;
    }
    uint64_t Var()
    {
        uint64_t value{};
        for (unsigned i = 0; i < 10; ++i)
        {
            const uint64_t b = Fixed(1);
            Check(i < 9 || b <= 1, "Compact varint overflow");
            value |= (b & 127) << (7 * i);
            if (b < 128)
            {
                Check(i == 0 || b != 0, "Noncanonical compact varint");
                return value;
            }
        }
        throw std::runtime_error("Compact varint overflow");
    }
    uint32_t Word()
    {
        const uint64_t n = Var();
        Check(n <= UINT32_MAX, "Compact word overflow");
        return static_cast<uint32_t>(n);
    }
    size_t Count(size_t maximum)
    {
        const uint64_t n = Var();
        Check(n <= maximum && n <= data.size() - pos, "Compact table limit");
        return static_cast<size_t>(n);
    }
    std::string Text(size_t maximum = 4096)
    {
        const size_t n = Count(maximum);
        return std::string(Take(n));
    }
    std::string Hash()
    {
        const std::string_view b = Take(32);
        constexpr char hex[] = "0123456789abcdef";
        std::string h;
        h.reserve(64);
        for (unsigned char c : b)
        {
            h += hex[c >> 4];
            h += hex[c & 15];
        }
        return h;
    }
};
const std::array<const char *, 7> Fields{"local_memory_size", "texture_bound", "guest_start_address", "guest_read_lowest", "guest_read_highest", "viewport_transform_state", "stage"};
// Not stored: both follow from the start address and the program size.
constexpr size_t StartAddress = 2, ReadLowest = 3, ReadHighest = 4;
const std::array<const char *, 4> Maps{"texture_types", "texture_pixel_formats", "cbuf_values", "cbuf_replacements"};
const std::array Encodings{"raw", "yaz0", "nso-lz4", "bktr-raw", "bktr-yaz0", "zstd", "bktr-zstd", "game-file"};
// A file of the game to search: its programs have no other place, and offset 0.
constexpr uint64_t GameFile = 7;
// Resources stored as BKTR spans of their bytes, rather than one range of one NCA.
bool Spanned(uint64_t kind)
{
    return kind == 3 || kind == 4 || kind == 6;
}
bool Zstd(uint64_t kind)
{
    return kind == 5 || kind == 6;
}
// The zstd dictionaries games ship are small: TotK's three are 128 KiB each.
constexpr uint64_t MaxZstdDictionary = 16 * 1024 * 1024;
// The resource a dictionary locator reads from: a zstd resource with no dictionary of its own.
JsonValue DictionaryResource(const JsonValue & dictionary)
{
    Allowed(dictionary, {"encoding", "file", "container_offset", "container_size", "decoded_size", "physical_spans", "resource_size", "resource_sha256", "offset", "size", "sha256"});
    const std::string encoding = dictionary["encoding"].asString();
    Check(encoding == "zstd" || encoding == "bktr-zstd", "Compact dictionary encoding");
    const uint64_t size = Number(dictionary["size"]);
    Check(size && size <= MaxZstdDictionary && dictionary["sha256"].isString(), "Compact dictionary bounds");
    JsonValue resource = dictionary;
    resource.removeMember("offset");
    resource.removeMember("size");
    resource.removeMember("sha256");
    return resource;
}
struct Span
{
    std::string file;
    uint64_t offset{}, size{};
};
struct Resource
{
    unsigned kind{};
    std::string file, hash, segment_hash;
    uint64_t offset{}, size{}, decoded_size{};
    std::vector<Span> spans;
    // A zstd frame's dictionary: bytes [offset, offset + size) of another zstd
    // resource, decoded, with their SHA-256. dictionary is that resource's index + 1.
    uint64_t dictionary{}, dictionary_offset{}, dictionary_size{};
    std::string dictionary_hash;
};
struct Locator
{
    uint32_t resource{};
    uint64_t offset{};
};
struct Program
{
    // Named by the first 8 bytes of the SHA-256 of its bytes; hash is the
    // emulator's own, found once loaded.
    std::string sha;
    uint64_t hash{};
    uint64_t size{};
    std::vector<Locator> locators;
};
bool Verify(std::string_view code, const Program & program, Timing::Metrics * timings)
{
    return Timing::Measure(timings, Timing::Phase::ResourceVerification, [&] {
        const std::array<unsigned char, SHA256::DIGEST_SIZE> digest = ResourceDigest(code);
        return code.size() == program.size && std::equal(program.sha.begin(), program.sha.end(), digest.begin(),
                                                         [](char a, unsigned char b) { return static_cast<unsigned char>(a) == b; });
    });
}
constexpr uint64_t NoSlot = ~uint64_t{};
// Recipe slot of a graphics environment stage: VertexA (6) first, then stages 0-4.
uint64_t GraphicsSlot(uint64_t stage)
{
    return stage == 6 ? 0 : stage < 5 ? stage + 1 : NoSlot;
}
struct Env
{
    uint32_t program{};
    std::array<uint32_t, 7> fields{};
    std::array<std::vector<std::pair<uint64_t, uint32_t>>, 4> maps;
    std::array<uint32_t, 3> workgroup{};
    uint32_t shared{};
    std::array<uint32_t, 8> passthrough{};
};
// Where one NCA named by a profile is, in the game containers beside the game.
struct ContentLocation
{
    // In an .nx the NCA is read through the archive: path is then the archive
    // path joined with the NCA name, a key only, and offset is 0.
    std::filesystem::path path;
    uint64_t offset{}, size{};
    std::shared_ptr<NxGame> nx;
    uint32_t file{};
    const GameContents::Open * open{}; // read through it: path is a key only, and offset is 0
};
// Reads the file that holds one content: a container, or an NCA of an .nx.
class ContentInput
{
public:
    void Open(const ContentLocation & content)
    {
        nx = content.nx;
        file = content.file;
        open = content.open;
        if (nx || open) return;
        input.close();
        input.clear();
        input.open(content.path, std::ios::binary);
        Check(bool(input), "Cannot open compact resource");
    }
    void Read(uint64_t offset, std::span<char> bytes)
    {
        if (open)
        {
            open->read(offset, bytes);
            return;
        }
        if (nx)
        {
            nx->Read(file, offset, bytes);
            return;
        }
        input.clear();
        input.seekg(static_cast<std::streamoff>(offset));
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        Check(bool(input), "Cannot read compact resource");
    }

private:
    std::ifstream input;
    std::shared_ptr<NxGame> nx;
    uint32_t file{};
    const GameContents::Open * open{};
};
using ContentMap = std::map<std::string, ContentLocation>;
const ContentLocation & Locate(const ContentMap & contents, const std::string & name)
{
    const ContentMap::const_iterator found = contents.find(name);
    if (found == contents.end())
        throw std::filesystem::filesystem_error("Game content not found", std::filesystem::u8path(name),
                                                std::make_error_code(std::errc::no_such_file_or_directory));
    return found->second;
}
std::string Bytes(const ContentMap & contents, const std::string & name, uint64_t off, uint64_t size, Timing::Metrics * timings)
{
    Timing::Timer timer(timings, Timing::Phase::ResourceIO);
    const ContentLocation & content = Locate(contents, name);
    Check(size <= MaxDecodedResource && off <= content.size && size <= content.size - off, "Compact resource range");
    std::string bytes(static_cast<size_t>(size), '\0');
    ContentInput in;
    in.Open(content);
    in.Read(content.offset + off, std::span(bytes));
    if (timings) timings->Add(Timing::Counter::ResourceReadBytes, size);
    return bytes;
}
// Limit read amplification and temporary memory while avoiding a seek/read for
// every small shader or patch span. These limits do not affect recipe ordering.
constexpr uint64_t ReadBatchBytes = 4 * 1024 * 1024;
constexpr uint64_t ReadBatchGap = 64 * 1024;
void ReadInto(ContentInput& input, uint64_t offset, std::span<char> bytes, Timing::Metrics* timings)
{
    Timing::Timer io(timings, Timing::Phase::ResourceIO);
    input.Read(offset, bytes);
    if (timings) timings->Add(Timing::Counter::ResourceReadBytes, bytes.size());
}
std::string SpanBytes(const ContentMap& contents, const Resource& resource, Timing::Metrics* timings)
{
    struct Read { const ContentLocation* content; uint64_t offset, size, destination; };
    std::vector<Read> reads;
    uint64_t destination{};
    // Resolve every dependency before allocating or reading a partial resource.
    // In particular, an absent older update must not cause large base reads.
    for (const Span& span : resource.spans) {
        const ContentLocation& content = Locate(contents, span.file);
        Check(span.offset <= content.size && span.size <= content.size - span.offset,
              "Compact resource range");
        reads.push_back({&content, content.offset + span.offset, span.size, destination});
        destination += span.size;
    }
    std::sort(reads.begin(), reads.end(), [](const Read& a, const Read& b) {
        return std::tie(a.content->path, a.offset) < std::tie(b.content->path, b.offset);
    });
    std::string raw(static_cast<size_t>(resource.size), '\0');
    ContentInput input;
    std::optional<std::filesystem::path> opened;
    for (size_t first = 0; first < reads.size();) {
        const Read& read = reads[first];
        if (opened != read.content->path) {
            input.Open(*read.content);
            opened = read.content->path;
        }
        size_t last = first + 1;
        uint64_t end = read.offset + read.size;
        while (last < reads.size()) {
            const Read& next = reads[last];
            const uint64_t next_end = std::max(end, next.offset + next.size);
            if (next.content->path != opened || (next.offset > end && next.offset - end > ReadBatchGap) ||
                next_end - read.offset > ReadBatchBytes) break;
            end = next_end; ++last;
        }
        if (last == first + 1) {
            ReadInto(input, read.offset, std::span(raw).subspan(read.destination, read.size), timings);
        } else {
            std::string batch(static_cast<size_t>(end - read.offset), '\0');
            ReadInto(input, read.offset, std::span(batch), timings);
            for (size_t i = first; i < last; ++i) {
                const Read& part = reads[i];
                std::copy_n(batch.data() + part.offset - read.offset, part.size,
                            raw.data() + part.destination);
            }
        }
        first = last;
    }
    return raw;
}
// A Yaz0 archive can include large textures after its last requested shader.
// Decode only enough local bytes to reconstruct every requested program. The
// caller still verifies each program hash; the full archive SHA is checked
// whenever decoding required the entire stored resource.
std::string Yaz0Programs(const ContentMap& contents, const Resource& resource, size_t prefix,
                         Timing::Metrics* timings)
{
    struct InputSpan { const ContentLocation* content; uint64_t offset, size, logical; };
    std::vector<InputSpan> spans;
    // Validate the complete locator/dependency set before trying a prefix.
    const auto add = [&](const std::string& file, uint64_t offset, uint64_t size, uint64_t logical) {
        const ContentLocation& content = Locate(contents, file);
        Check(offset <= content.size && size <= content.size - offset, "Compact resource range");
        spans.push_back({&content, content.offset + offset, size, logical});
    };
    if (Spanned(resource.kind)) {
        uint64_t logical{};
        for (const Span& span : resource.spans) {
            add(span.file, span.offset, span.size, logical); logical += span.size;
        }
    } else add(resource.file, resource.offset, resource.size, 0);
    std::map<std::filesystem::path, ContentInput> inputs;
    std::string raw;
    raw.reserve(static_cast<size_t>(resource.size));
    uint64_t count = std::min<uint64_t>(resource.size, 64 * 1024);
    for (;;) {
        const size_t loaded = raw.size();
        raw.resize(static_cast<size_t>(count));
        for (const InputSpan& span : spans) {
            const uint64_t begin = std::max<uint64_t>(loaded, span.logical);
            const uint64_t end = std::min(count, span.logical + span.size);
            if (begin >= end) continue;
            auto [it, fresh] = inputs.try_emplace(span.content->path);
            if (fresh) it->second.Open(*span.content);
            ReadInto(it->second, span.offset + begin - span.logical,
                     std::span(raw).subspan(begin, end - begin), timings);
        }
        if (count == resource.size && Spanned(resource.kind))
            Check(Hash(raw, timings) == resource.hash, "Compact resource fingerprint mismatch");
        try {
            return Timing::Measure(timings, Timing::Phase::ResourceDecompression, [&] {
                return DecodeYaz0(raw, prefix);
            });
        } catch (const std::runtime_error& error) {
            const std::string_view reason = error.what();
            // Retry only an incomplete input window. Malformed headers and
            // invalid backreferences are errors, not reasons to read more data.
            if (count == resource.size || (reason != "Truncated Yaz0" && reason != "Truncated Yaz0 literals")) throw;
            count = std::min(resource.size, count * 2);
        }
    }
}
// A zstd resource decoded whole: the frame names its dictionary and size.
std::string ZstdBytes(const ContentMap& contents, const Resource& resource, const ZstdDictionary* dictionary,
                      Timing::Metrics* timings)
{
    std::string raw = Spanned(resource.kind) ? SpanBytes(contents, resource, timings) :
        Bytes(contents, resource.file, resource.offset, resource.size, timings);
    if (Spanned(resource.kind)) Check(Hash(raw, timings) == resource.hash, "Compact resource fingerprint mismatch");
    return Timing::Measure(timings, Timing::Phase::ResourceDecompression, [&] {
        return DecodeZstd(raw, static_cast<size_t>(resource.decoded_size), dictionary);
    });
}
SharedShaderBytes Environment(const Env & env, std::shared_ptr<const std::string> program, Timing::Metrics * timings)
{
    const std::string_view code=*program;
    Check(env.fields[6] <= 6 && env.fields[2] == env.fields[3] && env.fields[4] >= env.fields[3] && uint64_t{env.fields[4]} - env.fields[3] + 8 == code.size(), "Compact environment bounds");
    Writer out;
    out.Fixed(code.size(), 8);
    for (const std::vector<std::pair<uint64_t, uint32_t>> & m : env.maps)
        out.Fixed(m.size(), 8);
    for (uint32_t n : env.fields)
        out.Fixed(n, 4);
    for (size_t i = 0; i < 4; ++i)
        for (const auto & [key, value] : env.maps[i])
        {
            out.Fixed(key, i < 2 ? 4 : 8);
            out.Fixed(value, 4);
        }
    if (env.fields[6] == 5)
    {
        for (uint32_t n : env.workgroup)
            out.Fixed(n, 4);
        out.Fixed(env.shared, 4);
    }
    else
    {
        Check(code.size() >= 80, "Compact graphics header size");
        out.bytes += code.substr(0, 80);
        if (env.fields[6] == 3)
            for (uint32_t n : env.passthrough)
                out.Fixed(n, 4);
    }
    return SharedShaderBytes::FromMetadata(std::move(out.bytes),std::move(program));
}
} // namespace

namespace
{
// Payload sections: four ASCII characters, read as a little-endian uint32_t.
constexpr uint32_t SectionTag(const char (&name)[5])
{
    return uint32_t(uint8_t(name[0])) | uint32_t(uint8_t(name[1])) << 8 | uint32_t(uint8_t(name[2])) << 16 | uint32_t(uint8_t(name[3])) << 24;
}
constexpr uint32_t MetaSection = SectionTag("META"), ContextSection = SectionTag("CTXT"), SourceSection = SectionTag("SRCF"),
              ResourceSection = SectionTag("RSRC"), ProgramSection = SectionTag("PROG"), EnvironmentSection = SectionTag("ENVS"),
              StateSection = SectionTag("STAT"), BindingSection = SectionTag("BIND"), RecipeSection = SectionTag("RCPS");
constexpr uint32_t SearchSection = SectionTag("SRCH"); // optional
// In the search section: a recipe the search of that version does not give.
constexpr uint64_t NotOfVersion = static_cast<uint64_t>(Likelihood::Unlikely) + 1;
constexpr std::array RequiredSections{MetaSection, ContextSection, SourceSection, ResourceSection, ProgramSection,
                                      EnvironmentSection, StateSection, BindingSection, RecipeSection};
constexpr uint64_t SectionRequired = 1;
// Compiler facts of an environment. Tags below OptionalFacts change compilation:
// a reader that does not know one must refuse the file.
enum Fact : uint32_t
{
    StartAddressFact = 1,
    LocalMemoryFact = 2,
    TextureBoundFact = 3,
    ViewportTransformFact = 4,
    SharedMemoryFact = 5,
    WorkgroupFact = 6,     // key: axis 0-2
    PassthroughFact = 7,   // key: geometry passthrough mask word 0-7
    CbufValueFact = 8,     // key: bank << 32 | byte offset
    CbufSizeFact = 9,      // key: bank
    TextureTableFact = 10, // compute: texture table entries
    TexturePoolFact = 11,  // graphics: texture pool entries
    SamplerPoolFact = 12,  // graphics: sampler pool entries | linked (bit 31)
    TextureTypeFact = 13,  // key: texture handle; value: GuestState::TextureTypeCode
    TextureFormatFact = 14, // key: texture handle; value: GuestState::TextureFormatCode
    CbufReplacementFact = 15, // key: bank << 32 | byte offset; value: 0 base instance, 1 base vertex, 2 draw ID
    OptionalFacts = 0x4000,
    // key: texture handle; value: samples. Asked only of a texture a shader queries and never
    // reads. Optional: a reader that does not know it builds the one sample shader it always did.
    TextureSamplesFact = OptionalFacts,
    // key: texture handle; value: Shader::TextureNumericType. Asked of a texture read as raw bits.
    // Optional: a reader that does not know it builds the float shader it always did.
    TextureNumericFact = OptionalFacts + 1,
};
constexpr uint64_t PoolTexturesKey = (uint64_t{UINT32_MAX} << 32) | (UINT32_MAX - 1);
constexpr uint64_t PoolSamplersKey = (uint64_t{UINT32_MAX} << 32) | (UINT32_MAX - 2);
constexpr uint64_t TextureTableKey = UINT64_MAX;
constexpr uint32_t TextureSamplesBank = UINT32_MAX - 1; // ShaderProfile::TEXTURE_SAMPLES_BANK
constexpr uint32_t TextureNumericBank = UINT32_MAX - 2; // ShaderProfile::TEXTURE_NUMERIC_BANK
// Portable stage numbers: pipeline order, then compute.
constexpr std::array<uint32_t, 7> PortableStage{1, 2, 3, 4, 5, 6, 0}; // indexed by Shader::Stage
constexpr std::array<uint32_t, 7> EmulatorStage{6, 0, 1, 2, 3, 4, 5}; // indexed by portable stage
constexpr uint32_t PortableCompute = 6;
struct FactEntry
{
    uint32_t tag{};
    uint64_t key{}, value{};
    std::strong_ordering operator<=>(const FactEntry &) const = default;
};
void AddFieldFact(std::vector<FactEntry> & facts, uint32_t tag, uint64_t value)
{
    if (value) facts.push_back({tag, 0, value});
}
std::vector<FactEntry> Facts(const Env & env)
{
    std::vector<FactEntry> facts;
    AddFieldFact(facts, StartAddressFact, env.fields[StartAddress]);
    AddFieldFact(facts, LocalMemoryFact, env.fields[0]);
    AddFieldFact(facts, TextureBoundFact, env.fields[1]);
    AddFieldFact(facts, ViewportTransformFact, env.fields[5]);
    const uint32_t stage = env.fields[6];
    if (stage == 5)
    {
        AddFieldFact(facts, SharedMemoryFact, env.shared);
        for (uint32_t axis = 0; axis < 3; ++axis)
            if (env.workgroup[axis]) facts.push_back({WorkgroupFact, axis, env.workgroup[axis]});
    }
    if (stage == 3)
        for (uint32_t word = 0; word < 8; ++word)
            if (env.passthrough[word]) facts.push_back({PassthroughFact, word, env.passthrough[word]});
    for (const auto & [handle, type] : env.maps[0])
        facts.push_back({TextureTypeFact, handle, GuestState::TextureTypeCode(type)});
    for (const auto & [handle, format] : env.maps[1])
    {
        const std::optional<uint32_t> code = GuestState::TextureFormatCode(format);
        Check(code.has_value(), "Texture format without a guest descriptor");
        facts.push_back({TextureFormatFact, handle, *code});
    }
    for (const auto & [key, value] : env.maps[2])
    {
        const uint64_t bank = key >> 32;
        if (key == TextureTableKey)
            facts.push_back({TextureTableFact, 0, value});
        else if (key == PoolTexturesKey)
            facts.push_back({TexturePoolFact, 0, value});
        else if (key == PoolSamplersKey)
            facts.push_back({SamplerPoolFact, 0, value});
        else if (bank == TextureSamplesBank)
            facts.push_back({TextureSamplesFact, static_cast<uint32_t>(key), value});
        else if (bank == TextureNumericBank)
            facts.push_back({TextureNumericFact, static_cast<uint32_t>(key), value});
        else
        {
            Check(bank < TextureNumericBank, "Unknown environment query");
            if (static_cast<uint32_t>(key) == UINT32_MAX)
                facts.push_back({CbufSizeFact, bank, value});
            else
                facts.push_back({CbufValueFact, key, value});
        }
    }
    for (const auto & [key, value] : env.maps[3])
        facts.push_back({CbufReplacementFact, key, value});
    std::sort(facts.begin(), facts.end());
    return facts;
}
void ApplyFieldFact(const FactEntry & fact, uint32_t & target)
{
    Check(fact.key == 0 && fact.value <= UINT32_MAX, "Invalid environment fact");
    target = static_cast<uint32_t>(fact.value);
}
// The inverse of Facts; false for a fact this version does not know.
void Apply(Env & env, const FactEntry & fact)
{
    Check(fact.value <= UINT32_MAX, "Invalid environment fact");
    const uint32_t value = static_cast<uint32_t>(fact.value);
    const uint32_t stage = env.fields[6];
    switch (fact.tag)
    {
    case StartAddressFact: ApplyFieldFact(fact, env.fields[StartAddress]); return;
    case LocalMemoryFact: ApplyFieldFact(fact, env.fields[0]); return;
    case TextureBoundFact: ApplyFieldFact(fact, env.fields[1]); return;
    case ViewportTransformFact: ApplyFieldFact(fact, env.fields[5]); return;
    case SharedMemoryFact: Check(stage == 5, "Invalid environment fact"); ApplyFieldFact(fact, env.shared); return;
    case WorkgroupFact: Check(stage == 5 && fact.key < 3, "Invalid environment fact"); env.workgroup[fact.key] = value; return;
    case PassthroughFact: Check(stage == 3 && fact.key < 8, "Invalid environment fact"); env.passthrough[fact.key] = value; return;
    case TextureTypeFact:
    {
        const std::optional<uint32_t> type = GuestState::ShaderTextureType(value);
        Check(fact.key <= UINT32_MAX && type.has_value(), "Invalid texture type fact");
        env.maps[0].emplace_back(fact.key, *type);
        return;
    }
    case TextureFormatFact:
    {
        const std::optional<uint32_t> format = GuestState::PixelFormat(value);
        Check(fact.key <= UINT32_MAX && format.has_value(), "Invalid texture format fact");
        env.maps[1].emplace_back(fact.key, *format);
        return;
    }
    case CbufValueFact:
        Check((fact.key >> 32) < UINT32_MAX && static_cast<uint32_t>(fact.key) != UINT32_MAX, "Invalid constant buffer fact");
        env.maps[2].emplace_back(fact.key, value);
        return;
    case CbufSizeFact:
        Check(fact.key < UINT32_MAX, "Invalid constant buffer fact");
        env.maps[2].emplace_back(fact.key << 32 | UINT32_MAX, value);
        return;
    case TextureTableFact: Check(fact.key == 0, "Invalid environment fact"); env.maps[2].emplace_back(TextureTableKey, value); return;
    case TexturePoolFact: Check(fact.key == 0, "Invalid environment fact"); env.maps[2].emplace_back(PoolTexturesKey, value); return;
    case SamplerPoolFact: Check(fact.key == 0, "Invalid environment fact"); env.maps[2].emplace_back(PoolSamplersKey, value); return;
    case CbufReplacementFact:
        Check((fact.key >> 32) < UINT32_MAX && ValidEnvironmentMapValue(3, value), "Invalid constant buffer fact");
        env.maps[3].emplace_back(fact.key, value);
        return;
    case TextureSamplesFact:
        Check(fact.key <= UINT32_MAX && value >= 1 && value <= 16, "Invalid texture samples fact");
        env.maps[2].emplace_back(uint64_t{TextureSamplesBank} << 32 | fact.key, value);
        return;
    case TextureNumericFact:
        Check(fact.key <= UINT32_MAX && value <= 2, "Invalid texture numeric type fact");
        env.maps[2].emplace_back(uint64_t{TextureNumericBank} << 32 | fact.key, value);
        return;
    }
    Check(fact.tag >= OptionalFacts, "Shader file made by a newer version");
}
// Constant buffer values are mostly floats: 4 bytes as they are, not a varint.
bool FixedValue(uint32_t tag)
{
    return tag == CbufValueFact;
}
// An environment's facts, in order: the tag (the gap after the previous tag), the
// key (the gap after the previous key of the same tag, else the key), the value.
void WriteFacts(Writer & out, const std::vector<FactEntry> & facts)
{
    out.Var(facts.size());
    for (size_t i = 0; i < facts.size(); ++i)
    {
        const FactEntry & fact = facts[i];
        const bool same = i && facts[i - 1].tag == fact.tag;
        out.Var(fact.tag - (i ? facts[i - 1].tag : 0));
        out.Var(same ? fact.key - facts[i - 1].key - 1 : fact.key);
        if (FixedValue(fact.tag))
            out.Fixed(fact.value, 4);
        else
            out.Var(fact.value);
    }
}
std::vector<FactEntry> ReadFacts(Reader & in, size_t maximum)
{
    std::vector<FactEntry> facts(in.Count(maximum));
    for (size_t i = 0; i < facts.size(); ++i)
    {
        FactEntry & fact = facts[i];
        const uint32_t previous = i ? facts[i - 1].tag : 0;
        const uint64_t delta = in.Var();
        Check(delta <= UINT32_MAX - previous, "Invalid environment fact");
        fact.tag = previous + static_cast<uint32_t>(delta);
        const uint64_t gap = in.Var();
        if (i && facts[i - 1].tag == fact.tag)
        {
            const uint64_t key = facts[i - 1].key;
            Check(key < UINT64_MAX && gap <= UINT64_MAX - key - 1, "Invalid environment fact");
            fact.key = key + 1 + gap;
        }
        else
            fact.key = gap;
        fact.value = FixedValue(fact.tag) ? in.Fixed(4) : in.Var();
    }
    return facts;
}
// One table of graphics or compute recipe bindings, stored once.
std::string GraphicsBinding(const JsonValue & r)
{
    Writer out;
    Check(r["cbuf_sizes"].isArray() && r["cbuf_sizes"].size() == 5 && r["texture_pool"].isArray() && r["texture_pool"].size() == 2,
          "Invalid graphics recipe arrays");
    for (const JsonValue & stage : r["cbuf_sizes"])
    {
        Check(stage.isArray() && stage.size() == 18, "Invalid constant buffer array");
        uint64_t mask{};
        for (unsigned bank = 0; bank < 18; ++bank)
            if (Number(stage[bank])) mask |= uint64_t{1} << bank;
        out.Var(mask);
        for (unsigned bank = 0; bank < 18; ++bank)
            if (const uint64_t size = Number(stage[bank])) out.Var(size);
    }
    for (const JsonValue & n : r["texture_pool"])
        out.Var(Number(n));
    return out.bytes;
}
std::string ComputeBinding(const JsonValue & r)
{
    Writer out;
    Check(r["cbuf_sizes"].isArray() && r["cbuf_sizes"].size() == 8, "Invalid compute recipe arrays");
    uint64_t mask{};
    for (unsigned bank = 0; bank < 8; ++bank)
        if (Number(r["cbuf_sizes"][bank])) mask |= uint64_t{1} << bank;
    out.Var(mask);
    for (unsigned bank = 0; bank < 8; ++bank)
        if (const uint64_t size = Number(r["cbuf_sizes"][bank])) out.Var(size);
    out.Var(Number(r["texture_table_size"]));
    return out.bytes;
}
// The program identity a shader key starts with: the start of its SHA-256.
std::string ProgramIdentityFromKey(const std::string & key)
{
    Check(key.size() == 64 && key.find_first_not_of("0123456789abcdef") == std::string::npos, "Invalid program key");
    std::string identity;
    for (size_t i = 0; i < 2 * ProgramIdentityBytes; i += 2)
        identity += static_cast<char>((HexDigit(key[i]) << 4) | HexDigit(key[i + 1]));
    return identity;
}
// Offsets are stored relative to the end of the previous program read from the same
// resource: programs that follow each other there store 0.
uint64_t ZigZag(int64_t n) { return (static_cast<uint64_t>(n) << 1) ^ static_cast<uint64_t>(n >> 63); }
int64_t UnZigZag(uint64_t n) { return static_cast<int64_t>(n >> 1) ^ -static_cast<int64_t>(n & 1); }
Env EnvironmentFromJson(const JsonValue & env, uint32_t program, uint64_t program_size)
{
    Allowed(env, {"shader", "local_memory_size", "texture_bound", "guest_start_address", "guest_read_lowest", "guest_read_highest",
                  "viewport_transform_state", "stage", "texture_types", "texture_pixel_formats", "cbuf_values", "cbuf_replacements",
                  "workgroup_size", "shared_memory_size", "program_header_sha256", "gp_passthrough_mask"});
    Env result;
    result.program = program;
    for (size_t field = 0; field < Fields.size(); ++field)
    {
        const uint64_t n = Number(env[Fields[field]]);
        Check(n <= UINT32_MAX, "Compact environment bounds");
        result.fields[field] = static_cast<uint32_t>(n);
    }
    const uint64_t start = result.fields[StartAddress];
    Check(result.fields[6] <= 6 && result.fields[ReadLowest] == start && program_size >= 8 &&
              uint64_t{result.fields[ReadHighest]} == start + program_size - 8,
          "Compact environment bounds");
    for (size_t m = 0; m < Maps.size(); ++m)
    {
        Check(env[Maps[m]].isArray(), "Invalid environment map");
        for (const JsonValue & pair : env[Maps[m]])
        {
            Check(pair.isArray() && pair.size() == 2, "Invalid environment map entry");
            const uint64_t key = Number(pair[0]), value = Number(pair[1]);
            Check((m >= 2 || key <= UINT32_MAX) && value <= UINT32_MAX && ValidEnvironmentMapValue(m, static_cast<uint32_t>(value)),
                  "Invalid environment map entry");
            result.maps[m].emplace_back(key, static_cast<uint32_t>(value));
        }
        std::sort(result.maps[m].begin(), result.maps[m].end());
        Check(std::adjacent_find(result.maps[m].begin(), result.maps[m].end(),
                                 [](const std::pair<uint64_t, uint32_t> & a, const std::pair<uint64_t, uint32_t> & b) { return a.first == b.first; }) == result.maps[m].end(),
              "Duplicate environment map key");
    }
    if (result.fields[6] == 5)
    {
        Check(env["workgroup_size"].isArray() && env["workgroup_size"].size() == 3, "Invalid compute dimensions");
        for (unsigned i = 0; i < 3; ++i)
            result.workgroup[i] = static_cast<uint32_t>(Number(env["workgroup_size"][i]));
        result.shared = static_cast<uint32_t>(Number(env["shared_memory_size"]));
    }
    else if (result.fields[6] == 3)
    {
        Check(env["gp_passthrough_mask"].isArray() && env["gp_passthrough_mask"].size() == 8, "Invalid geometry mask");
        for (unsigned i = 0; i < 8; ++i)
            result.passthrough[i] = static_cast<uint32_t>(Number(env["gp_passthrough_mask"][i]));
    }
    return result;
}
std::string ProfileText(const JsonValue & profile, const char * field)
{
    Check(profile[field].isNull() || profile[field].isString(), "Invalid profile description");
    return profile[field].isNull() ? std::string{} : profile[field].asString();
}
std::vector<std::string> RecipeContexts(const JsonValue & profile, const JsonValue & r)
{
    std::vector<std::string> result;
    if (!r["source_contexts"].isNull())
    {
        Check(r["source_context"].isNull() && r["source_contexts"].isArray(), "Invalid recipe contexts");
        for (const JsonValue & context : r["source_contexts"])
            if (std::find(result.begin(), result.end(), context.asString()) == result.end()) result.push_back(context.asString());
    }
    else if (const std::string context = r["source_context"].isNull() ? profile["source_context"].asString() : r["source_context"].asString();
             !context.empty())
        result.push_back(context);
    Check(std::find(result.begin(), result.end(), std::string{}) == result.end(), "Invalid recipe contexts");
    return result;
}
void WriteRegisters(Writer & table, const GuestState::Registers & registers)
{
    table.Var(registers.size());
    uint32_t previous{};
    for (size_t i = 0; i < registers.size(); ++i)
    {
        table.Var(i ? registers[i].first - previous - 1 : registers[i].first);
        table.Var(registers[i].second);
        previous = registers[i].first;
    }
}
} // namespace

std::string PackCompact(const JsonValue & profile, int compression_level)
{
    Allowed(profile, {"format", "version", "title_id", "guest_state_version", "content_label", "revision", "note", "full_game", "versions",
                      "shaders", "environments", "recipes", "unresolved_recipes", "source_files", "source_context", "search_method"});
    Check(profile["shaders"].isObject() && profile["shaders"].size() <= ProfileLimits{}.programs && profile["environments"].isObject() &&
              profile["environments"].size() <= ProfileLimits{}.environments && profile["recipes"].isArray() &&
              profile["recipes"].size() <= ProfileLimits{}.recipes,
          "Compact table limit");
    const std::string title = profile["title_id"].asString();
    Check(title.size() == 16 && title.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos, "Compact title syntax");
    const std::string label = ProfileText(profile, "content_label"), revision = ProfileText(profile, "revision"), note = ProfileText(profile, "note");
    Check(ValidProfileText(label, 4096) && ValidProfileText(revision, MaxRevision) && ValidProfileText(note, MaxNote),
          "Invalid profile description");
    Check(Number(profile["guest_state_version"]) == 1, "Compact guest state version");
    Check(profile["version"].asUInt64() == 2 && profile["format"].asString() == "nxshader", "Compact encoder requires v2 metadata");
    Check(profile["full_game"].isNull() || profile["full_game"].isBool(), "Invalid profile flags");
    std::vector<std::pair<uint32_t, std::string>> sections;
    {
        Writer meta;
        meta.Fixed(std::stoull(title, nullptr, 16), 8);
        meta.Text(label);
        meta.Text(revision);
        meta.Text(note);
        // Bit 0: the recordings cover the whole game.
        meta.Var(profile["full_game"].asBool() ? 1 : 0);
        sections.emplace_back(MetaSection, std::move(meta.bytes));
    }
    std::set<std::string> source_names;
    {
        Writer files;
        Check((profile["source_files"].isNull() || profile["source_files"].isArray()) && profile["source_files"].size() <= 1024,
              "Invalid source file table");
        files.Var(profile["source_files"].size());
        for (const JsonValue & file : profile["source_files"])
        {
            Allowed(file, {"name", "size", "header"});
            source_names.insert(file["name"].asString());
            files.Text(file["name"].asString());
            files.Var(Number(file["size"]));
            files.Hash(file["header"].asString());
        }
        sections.emplace_back(SourceSection, std::move(files.bytes));
    }
    std::map<std::string, size_t> context_ids;
    std::vector<std::string> contexts;
    const auto intern = [&](const std::string & context) {
        if (!context.empty() && context_ids.emplace(context, contexts.size() + 1).second) contexts.push_back(context);
    };
    intern(profile["source_context"].asString());
    for (const JsonValue & r : profile["recipes"])
        for (const std::string & context : RecipeContexts(profile, r))
            intern(context);
    Check(contexts.size() <= 65536, "Compact context limit");
    const auto context_index = [&](const std::string & context) { return context.empty() ? 0 : context_ids.at(context); };
    {
        Writer table;
        Check(profile["versions"].isNull() || profile["versions"].isObject(), "Invalid profile versions");
        table.Var(contexts.size());
        for (const std::string & context : contexts)
        {
            table.Hash(context);
            // Base and update version numbers, for people only.
            const JsonValue & version = profile["versions"][context];
            for (const char * field : {"base", "update"})
            {
                const std::string value = version[field].isString() ? version[field].asString() : std::string{};
                Check(ValidProfileText(value, MaxVersionText), "Invalid profile version");
                table.Text(value);
            }
        }
        table.Var(context_index(profile["source_context"].asString()));
        sections.emplace_back(ContextSection, std::move(table.bytes));
    }
    // Programs: one per distinct SHA-256, only those a recipe uses.
    std::map<std::string, std::string> program_of_key; // shader key -> identity
    std::set<std::string> used_environments;
    for (const JsonValue & r : profile["recipes"])
    {
        Check(r["environments"].isArray() && !r["environments"].empty() && r["environments"].size() <= 6, "Invalid recipe environments");
        for (const JsonValue & id : r["environments"])
        {
            const JsonValue & env = profile["environments"][id.asString()];
            Check(env.isObject() && env["shader"].isString(), "Unknown recipe environment");
            const std::string key = env["shader"].asString();
            Check(profile["shaders"][key].isObject(), "Unknown recipe program");
            program_of_key.emplace(key, ProgramIdentityFromKey(key));
            used_environments.insert(id.asString());
        }
    }
    std::vector<std::string> keys;
    for (const auto & [key, identity] : program_of_key)
        keys.push_back(key);
    std::map<std::string, std::string> locator_keys;
    for (const std::string & key : keys)
        locator_keys.emplace(key, Canonical(profile["shaders"][key]["references"]));
    std::sort(keys.begin(), keys.end(), [&](const std::string & a, const std::string & b) { return std::tie(locator_keys.at(a), a) < std::tie(locator_keys.at(b), b); });
    std::vector<JsonValue> resources;
    std::map<std::string, size_t> resource_ids;
    struct Ref
    {
        std::string identity;
        uint64_t size{};
        std::vector<std::pair<size_t, uint64_t>> locators; // resource, offset
    };
    std::vector<Ref> programs;
    std::map<std::string, size_t> program_ids; // identity -> index
    for (const std::string & key : keys)
    {
        const JsonValue & shader = profile["shaders"][key];
        Allowed(shader, {"size", "references"});
        Check(shader["references"].isArray() && shader["references"].size() >= 1 && shader["references"].size() <= MaxProgramLocators,
              "Compact program locator count");
        const std::string & identity = program_of_key.at(key);
        const uint64_t size = Number(shader["size"]);
        Check(size && size % 8 == 0 && size <= 1024 * 1024, "Compact program bounds");
        auto [found, inserted] = program_ids.emplace(identity, programs.size());
        if (inserted) programs.push_back({identity, size, {}});
        Ref & ref = programs[found->second];
        Check(ref.size == size, "Two programs share one SHA-256");
        for (unsigned i = 0; i < shader["references"].size(); ++i)
        {
            JsonValue descriptor = shader["references"][i];
            Allowed(descriptor, {"encoding", "file", "offset", "size", "container_offset", "container_size", "decoded_size", "container_sha256",
                                 "segment_sha256", "physical_spans", "resource_size", "resource_sha256", "dictionary"});
            const uint64_t offset = Number(descriptor["offset"]);
            Check(Number(descriptor["size"]) == size, "Compact locator size");
            descriptor.removeMember("offset");
            descriptor.removeMember("size");
            // A dictionary's resource is listed before the resources that use it.
            if (descriptor.isMember("dictionary"))
            {
                JsonValue dictionary = DictionaryResource(descriptor["dictionary"]);
                std::string dictionary_key = Canonical(dictionary);
                if (resource_ids.emplace(std::move(dictionary_key), resources.size()).second) resources.push_back(std::move(dictionary));
            }
            const std::string resource_key = Canonical(descriptor);
            auto [it, fresh] = resource_ids.emplace(resource_key, resources.size());
            if (fresh) resources.push_back(std::move(descriptor));
            const std::pair locator{it->second, offset};
            // A program both game versions contain keeps one locator per version.
            if (std::find(ref.locators.begin(), ref.locators.end(), locator) == ref.locators.end() && ref.locators.size() < MaxProgramLocators)
                ref.locators.push_back(locator);
        }
    }
    {
        Writer table;
        table.Var(resources.size());
        for (const JsonValue & resource : resources)
        {
            const std::string encoding = resource["encoding"].asString();
            const auto it = std::find(Encodings.begin(), Encodings.end(), encoding);
            Check(it != Encodings.end(), "Unknown compact resource encoding");
            const uint64_t kind = static_cast<uint64_t>(it - Encodings.begin());
            table.Var(kind);
            Check(Spanned(kind) || kind == GameFile || source_names.contains(resource["file"].asString()), "Resource outside the game contents");
            for (const JsonValue & span : resource["physical_spans"])
                Check(source_names.contains(span["file"].asString()), "Resource outside the game contents");
            if (!Spanned(kind)) table.Text(resource["file"].asString());
            if (kind == 1 || kind == 2 || kind == 5)
            {
                table.Var(Number(resource["container_offset"]));
                table.Var(Number(resource["container_size"]));
            }
            if (kind == 2)
            {
                table.Var(Number(resource["decoded_size"]));
                table.Hash(resource["container_sha256"].asString());
                table.Hash(resource["segment_sha256"].asString());
            }
            if (Spanned(kind))
            {
                table.Var(Number(resource["resource_size"]));
                table.Hash(resource["resource_sha256"].asString());
                table.Var(resource["physical_spans"].size());
                for (const JsonValue & span : resource["physical_spans"])
                {
                    table.Text(span["file"].asString());
                    table.Var(Number(span["offset"]));
                    table.Var(Number(span["size"]));
                }
            }
            if (Zstd(kind))
            {
                table.Var(Number(resource["decoded_size"]));
                if (!resource.isMember("dictionary"))
                {
                    table.Var(0);
                    continue;
                }
                const JsonValue & dictionary = resource["dictionary"];
                table.Var(resource_ids.at(Canonical(DictionaryResource(dictionary))) + 1);
                table.Var(Number(dictionary["offset"]));
                table.Var(Number(dictionary["size"]));
                table.Hash(dictionary["sha256"].asString());
            }
        }
        sections.emplace_back(ResourceSection, std::move(table.bytes));
    }
    // Programs in the order they are found in the game, so their offsets mostly store 0.
    {
        std::vector<size_t> order(programs.size());
        std::iota(order.begin(), order.end(), size_t{});
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return programs[a].locators.front() < programs[b].locators.front(); });
        std::vector<Ref> sorted;
        for (const size_t i : order)
            sorted.push_back(std::move(programs[i]));
        programs = std::move(sorted);
        for (size_t i = 0; i < programs.size(); ++i)
            program_ids[programs[i].identity] = i;
    }
    {
        Writer table;
        table.Var(programs.size());
        std::map<size_t, uint64_t> ends;
        for (const Ref & p : programs)
        {
            table.Var(p.size / 8);
            table.bytes += p.identity;
            table.Var(p.locators.size());
            for (const auto & [resource, offset] : p.locators)
            {
                table.Var(resource);
                uint64_t & end = ends[resource];
                table.Var(ZigZag(static_cast<int64_t>(offset - end)));
                if (resources[resource]["encoding"].asString() != Encodings[GameFile]) end = offset + p.size;
            }
        }
        sections.emplace_back(ProgramSection, std::move(table.bytes));
    }
    // Environments: program, portable stage, then their facts; identical ones once.
    // Sorted by program: environments of one program differ little, which zstd sees.
    std::map<std::string, size_t> env_ids;
    {
        struct Encoded
        {
            uint32_t program{}, stage{};
            std::vector<FactEntry> facts;
            std::strong_ordering operator<=>(const Encoded &) const = default;
        };
        std::vector<std::pair<Encoded, std::string>> encoded; // environment, id
        for (const std::string & id : used_environments)
        {
            const JsonValue & json = profile["environments"][id];
            const size_t program = program_ids.at(program_of_key.at(json["shader"].asString()));
            const Env env = EnvironmentFromJson(json, static_cast<uint32_t>(program), programs[program].size);
            Check(env.fields[6] == 5 || programs[program].size >= 80, "Compact graphics header size");
            encoded.emplace_back(Encoded{static_cast<uint32_t>(program), PortableStage[env.fields[6]], Facts(env)}, id);
        }
        std::sort(encoded.begin(), encoded.end());
        std::vector<const Encoded *> unique;
        for (const auto & [env, id] : encoded)
        {
            if (unique.empty() || *unique.back() != env) unique.push_back(&env);
            env_ids[id] = unique.size() - 1;
        }
        Writer table;
        table.Var(unique.size());
        uint32_t previous{};
        for (const Encoded * env : unique)
        {
            // Sorted by program: the gap after the previous environment's program.
            table.Var(env->program - previous);
            previous = env->program;
            table.Var(env->stage);
            WriteFacts(table, env->facts);
        }
        sections.emplace_back(EnvironmentSection, std::move(table.bytes));
    }
    // Guest states as Maxwell 3D registers: the most common value of each register
    // once, then each state's differences from it.
    std::map<std::string, size_t> state_ids;
    {
        std::vector<GuestState::Registers> states;
        for (const JsonValue & r : profile["recipes"])
        {
            if (r["kind"].asString() != "graphics") continue;
            Check(r["guest_words"].isArray(), "Compact guest state ABI");
            const std::string key = Canonical(r["guest_words"]);
            if (state_ids.contains(key)) continue;
            std::vector<uint32_t> words;
            for (const JsonValue & n : r["guest_words"])
            {
                Check(Number(n) <= UINT32_MAX, "State word overflow");
                words.push_back(static_cast<uint32_t>(Number(n)));
            }
            std::optional<GuestState::Registers> registers = GuestState::FromWords(words);
            Check(registers.has_value(), "Guest state without Maxwell registers");
            state_ids[key] = states.size();
            states.push_back(std::move(*registers));
        }
        std::map<uint32_t, std::map<uint32_t, size_t>> counts; // register -> value -> states
        for (const GuestState::Registers & state : states)
            for (const auto & [key, value] : state)
                ++counts[key][value];
        GuestState::Registers base;
        for (const auto & [key, values] : counts)
        {
            size_t present{}, best{};
            uint32_t value{};
            for (const auto & [v, n] : values)
            {
                present += n;
                if (n > best) { best = n; value = v; }
            }
            // A register a state leaves out is 0, which is then the most common value.
            if (best > states.size() - present) base.emplace_back(key, value);
        }
        Writer table;
        WriteRegisters(table, base);
        table.Var(states.size());
        for (const GuestState::Registers & state : states)
        {
            // Registers where the state differs from the base: its value, 0 included.
            GuestState::Registers patch;
            size_t a{}, b{};
            while (a < state.size() || b < base.size())
            {
                if (b == base.size() || (a < state.size() && state[a].first < base[b].first))
                    patch.push_back(state[a++]);
                else if (a == state.size() || base[b].first < state[a].first)
                    patch.emplace_back(base[b++].first, 0);
                else
                {
                    if (state[a].second != base[b].second) patch.push_back(state[a]);
                    ++a;
                    ++b;
                }
            }
            WriteRegisters(table, patch);
        }
        sections.emplace_back(StateSection, std::move(table.bytes));
    }
    // Recipe bindings: constant buffer sizes and pool sizes, each distinct table once.
    std::map<std::string, size_t> graphics_bindings, compute_bindings;
    for (const JsonValue & r : profile["recipes"])
    {
        std::map<std::string, size_t> & table = r["kind"].asString() == "compute" ? compute_bindings : graphics_bindings;
        table.emplace(r["kind"].asString() == "compute" ? ComputeBinding(r) : GraphicsBinding(r), table.size());
    }
    {
        Writer table;
        for (const std::map<std::string, size_t> * bindings : {&graphics_bindings, &compute_bindings})
        {
            std::vector<const std::string *> ordered(bindings->size());
            for (const auto & [bytes, index] : *bindings)
                ordered[index] = &bytes;
            table.Var(ordered.size());
            for (const std::string * bytes : ordered)
                table.bytes += *bytes;
        }
        sections.emplace_back(BindingSection, std::move(table.bytes));
    }
    {
        // One entry per distinct recipe, at its first position, with the game versions
        // of every copy: synthetic only if every copy is, played if any copy was.
        struct Entry
        {
            bool compute{};
            size_t state{}, binding{};
            std::vector<std::pair<uint32_t, size_t>> envs; // portable stage, environment
            std::vector<size_t> contexts;
            bool synthetic{}, played{};
            std::map<size_t, Likelihood> searched; // by version
        };
        std::map<std::string, size_t> seen;
        std::vector<Entry> table;
        for (const JsonValue & r : profile["recipes"])
        {
            Allowed(r, {"kind", "guest_words", "shader_hashes", "cbuf_sizes", "texture_pool", "environments", "shader_hash", "shared_memory_size",
                        "workgroup_size", "texture_table_size", "source_context", "source_contexts", "synthetic", "played", "likelihood"});
            Check((r["synthetic"].isNull() || r["synthetic"].isBool()) && (r["played"].isNull() || r["played"].isBool()), "Invalid recipe origin");
            const std::string kind = r["kind"].asString();
            Check(kind == "compute" || kind == "graphics", "Invalid recipe kind");
            const bool compute = kind == "compute";
            Writer body;
            body.Var(compute ? 1 : 0);
            Entry recipe{compute};
            uint32_t previous_stage{};
            for (unsigned i = 0; i < r["environments"].size(); ++i)
            {
                const std::string id = r["environments"][i].asString();
                const uint32_t stage = PortableStage.at(static_cast<size_t>(Number(profile["environments"][id]["stage"])));
                Check(compute ? (r["environments"].size() == 1 && stage == PortableCompute)
                              : (stage < PortableCompute && (i == 0 || stage > previous_stage)),
                      "Recipe stage order mismatch");
                previous_stage = stage;
                recipe.envs.emplace_back(stage, env_ids.at(id));
            }
            if (compute)
            {
                recipe.binding = compute_bindings.at(ComputeBinding(r));
                const JsonValue & env = profile["environments"][r["environments"][0].asString()];
                Check(Number(r["shared_memory_size"]) == Number(env["shared_memory_size"]) &&
                          Canonical(r["workgroup_size"]) == Canonical(env["workgroup_size"]),
                      "Compute recipe/environment dimensions mismatch");
            }
            else
            {
                Check(r["shader_hashes"].isArray() && r["shader_hashes"].size() == 6, "Invalid graphics recipe arrays");
                size_t active{};
                for (const JsonValue & n : r["shader_hashes"])
                    active += Number(n) != 0;
                Check(active == recipe.envs.size(), "Recipe program count mismatch");
                recipe.state = state_ids.at(Canonical(r["guest_words"]));
                recipe.binding = graphics_bindings.at(GraphicsBinding(r));
            }
            body.Var(recipe.state);
            body.Var(recipe.binding);
            for (const auto & [stage, id] : recipe.envs)
            {
                body.Var(stage);
                body.Var(id);
            }
            const bool synthetic = r["synthetic"].asBool(), played = r["played"].asBool();
            const auto [found, inserted] = seen.emplace(body.bytes, table.size());
            if (inserted)
            {
                recipe.synthetic = synthetic;
                recipe.played = played;
                table.push_back(std::move(recipe));
            }
            Entry & entry = table[found->second];
            entry.synthetic = entry.synthetic && synthetic;
            entry.played = entry.played || played;
            Check(r["likelihood"].isNull() || r["likelihood"].isObject(), "Invalid recipe likelihood");
            if (r["likelihood"].isObject())
                for (const std::string & context : r["likelihood"].GetMemberNames())
                {
                    const uint64_t likelihood = Number(r["likelihood"][context]);
                    Check(likelihood < NotOfVersion, "Invalid recipe likelihood");
                    const auto [kept, added] = entry.searched.emplace(context_index(context), static_cast<Likelihood>(likelihood));
                    if (!added) kept->second = std::min(kept->second, static_cast<Likelihood>(likelihood));
                }
            for (const std::string & context : RecipeContexts(profile, r))
                if (const size_t index = context_index(context); std::find(entry.contexts.begin(), entry.contexts.end(), index) == entry.contexts.end())
                    entry.contexts.push_back(index);
        }
        Writer out;
        out.Var(table.size());
        for (const Entry & entry : table)
        {
            // Origin: bit 0 synthetic, bit 1 played. Recorded recipes are seen in play by definition.
            out.Var((entry.synthetic ? 1 : 0) | (entry.synthetic && entry.played ? 2 : 0));
            out.Var(entry.contexts.size());
            for (const size_t index : entry.contexts)
                out.Var(index);
            out.Var(entry.compute ? 1 : 0);
            if (!entry.compute)
            {
                out.Var(entry.state);
                // Stages present: bit n for portable stage n.
                uint64_t mask{};
                for (const auto & [stage, id] : entry.envs)
                    mask |= uint64_t{1} << stage;
                out.Var(mask);
            }
            out.Var(entry.binding);
            for (const auto & [stage, id] : entry.envs)
            {
                out.Var(id);
            }
        }
        sections.emplace_back(RecipeSection, std::move(out.bytes));
        if (!profile["search_method"].isNull())
        {
            Writer search;
            search.Var(Number(profile["search_method"]));
            std::set<size_t> versions;
            for (const Entry & entry : table)
                for (const auto & [version, likelihood] : entry.searched) versions.insert(version);
            Check(!versions.empty(), "A search of no version");
            search.Var(versions.size());
            for (const size_t version : versions)
            {
                search.Var(version);
                for (const Entry & entry : table)
                {
                    if (!entry.synthetic || entry.played) continue;
                    const std::map<size_t, Likelihood>::const_iterator found = entry.searched.find(version);
                    search.Var(found == entry.searched.end() ? NotOfVersion : static_cast<uint64_t>(found->second));
                }
            }
            sections.emplace_back(SearchSection, std::move(search.bytes));
        }
    }
    Writer payload;
    payload.Var(sections.size());
    for (const auto & [tag, body] : sections)
    {
        payload.Fixed(tag, 4);
        payload.Var(tag == SearchSection ? 0 : SectionRequired);
        payload.Var(body.size());
    }
    for (const auto & [tag, body] : sections)
        payload.bytes += body;
    Check(payload.bytes.size() <= MaxProfilePayloadBytes, "Compact profile size limit");
    return Pack(payload.bytes, compression_level);
}

namespace
{
// One NCA of the game versions the profile was exported from.
struct SourceFile
{
    std::string name;
    uint64_t size{};
    std::string header; // SHA-256 of its first 4 KiB.
};
// A header is only a lookup hint. Decryption tools can rewrite it while keeping
// shader resources at the same offsets. Probe small, fingerprinted resources in
// same-sized NCAs, then retain the normal verification of every loaded shader.
struct ContentProbe
{
    std::vector<Span> spans;
    std::string hash;
    const Program * program{}; // Null for a resource fingerprint.
    uint64_t size{};
};
using ContentProbes = std::map<std::string, std::vector<ContentProbe>>;

ContentProbes MakeContentProbes(const std::vector<Resource>& resources,
                               const std::vector<Program>& programs,
                               const std::vector<size_t>& needed_programs)
{
    constexpr uint64_t MaxProbeBytes = 4 * 1024 * 1024;
    ContentProbes probes;
    std::set<size_t> seen;
    for (const size_t id : needed_programs) {
        const Program& program = programs[id];
        for (const Locator& locator : program.locators) {
            const Resource& resource = resources[locator.resource];
            if (resource.kind == GameFile) continue;
            if (resource.kind == 0) {
                if (program.size <= MaxProbeBytes)
                    probes[resource.file].push_back({{{resource.file, locator.offset, program.size}},
                                                     {}, &program, program.size});
            } else if (!resource.hash.empty() && resource.size <= MaxProbeBytes &&
                       seen.insert(locator.resource).second) {
                std::vector<Span> spans = Spanned(resource.kind) ? resource.spans :
                    std::vector<Span>{{resource.file, resource.offset, resource.size}};
                if (spans.empty()) continue;
                const std::string file = spans.front().file;
                if (std::all_of(spans.begin(), spans.end(), [&](const Span& span) { return span.file == file; }))
                    probes[file].push_back({std::move(spans), resource.hash, nullptr, resource.size});
            }
        }
    }
    for (auto& [file, choices] : probes) {
        std::stable_sort(choices.begin(), choices.end(), [](const ContentProbe& a, const ContentProbe& b) { return a.size < b.size; });
        if (choices.size() > 4) choices.resize(4);
    }
    return probes;
}

bool MatchesContentProbe(const ContentLocation& content, const ContentProbe& probe,
                         Timing::Metrics* timings)
{
    ContentInput input;
    input.Open(content);
    std::string bytes(static_cast<size_t>(probe.size), '\0');
    size_t destination{};
    for (const Span& span : probe.spans) {
        if (span.offset > content.size || span.size > content.size - span.offset) return false;
        ReadInto(input, content.offset + span.offset,
                 std::span(bytes).subspan(destination, span.size), timings);
        destination += span.size;
    }
    return probe.hash.empty() ? Verify(bytes, *probe.program, timings) : Hash(bytes, timings) == probe.hash;
}

bool NamedAfterTitle(const std::filesystem::path & path, std::string_view title)
{
    const std::u8string utf8 = path.filename().u8string();
    std::string name(utf8.begin(), utf8.end());
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return c < 128 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c); });
    return name.find(title) != std::string::npos;
}
// Finds the needed NCAs in any NSP or XCI directly inside root. Size and the hash
// of the first 4 KiB identify an NCA; every program read from it is still verified.
ContentMap LocateContents(const std::filesystem::path & root, uint64_t title_id, const std::vector<SourceFile> & sources,
                          const std::set<std::string> & needed, Timing::Metrics * timings, const ResourceProgress & progress,
                          ContentProbes probes, const GameContents * game)
{
    ContentMap found;
    std::map<std::string, std::vector<ContentLocation>> alternatives;
    std::vector<const SourceFile *> pending;
    for (const SourceFile & source : sources)
        if (needed.contains(source.name)) pending.push_back(&source);
    if (game)
        for (const GameContents::Open & content : game->open)
        {
            std::string header(static_cast<size_t>(std::min<uint64_t>(content.size, 4096)), '\0');
            content.read(0, std::span(header));
            header = Hash(header, timings);
            std::erase_if(pending, [&](const SourceFile * source) {
                if (source->size != content.size) return false;
                ContentLocation location{std::filesystem::u8path(source->name), 0, content.size, {}, 0, &content};
                const bool same = source->header == header;
                (same ? found[source->name] : alternatives[source->name].emplace_back()) = std::move(location);
                return same;
            });
        }
    if (pending.empty()) return found;
    std::vector<std::filesystem::path> containers;
    size_t entries{};
    std::error_code error;
    for (std::filesystem::directory_iterator it(root, error); !error && it != std::filesystem::directory_iterator{}; it.increment(error))
    {
        Check(++entries <= 4096, "Local resource directory limit");
        std::error_code ignored;
        const std::u8string name = it->path().filename().u8string();
        const std::string utf8(name.begin(), name.end());
        if (it->is_regular_file(ignored) && (IsGameContainerName(utf8) || IsNxName(utf8)))
            containers.push_back(it->path());
    }
    // A shared game folder holds many titles: dumps named after this one first.
    char title[17];
    std::snprintf(title, sizeof(title), "%016llx", static_cast<unsigned long long>(title_id));
    const std::string_view title_prefix(title, 13);
    std::sort(containers.begin(), containers.end(), [&](const std::filesystem::path & a, const std::filesystem::path & b) {
        return std::make_pair(!NamedAfterTitle(a, title_prefix), a) < std::make_pair(!NamedAfterTitle(b, title_prefix), b);
    });
    for (const std::filesystem::path & path : containers)
    {
        if (pending.empty()) break;
        Check(!progress || progress(0, 1), "Shader profile operation cancelled");
        try
        {
            Timing::Timer timer(timings, Timing::Phase::ResourceIO);
            const std::u8string utf8 = path.filename().u8string();
            if (IsNxName(std::string(utf8.begin(), utf8.end())))
            {
                // Every snapshot: a profile may name the NCAs of any version kept.
                std::shared_ptr<NxGame> game = std::make_shared<NxGame>(path);
                for (const NxGame::Nca & nca : game->AllContents())
                {
                    std::string header;
                    for (std::vector<const SourceFile *>::iterator it = pending.begin(); it != pending.end();)
                    {
                        if ((*it)->size != nca.size) { ++it; continue; }
                        if (header.empty())
                        {
                            std::string bytes(static_cast<size_t>(std::min<uint64_t>(nca.size, 4096)), '\0');
                            game->Read(nca.file, 0, std::span(bytes));
                            header = Hash(bytes, timings);
                        }
                        if (header != (*it)->header) { ++it; continue; }
                        found[(*it)->name] = {path / std::u8string(nca.name.begin(), nca.name.end()), 0, nca.size, game, nca.file};
                        it = pending.erase(it);
                    }
                }
                continue;
            }
            const std::uintmax_t length = std::filesystem::file_size(path);
            std::ifstream in(path, std::ios::binary);
            const auto read = [&](uint64_t off, uint64_t size) {
                Check(off <= length && size <= length - off && size <= 64 * 1024 * 1024, "Game container range");
                std::string bytes(static_cast<size_t>(size), '\0');
                in.clear();
                in.seekg(static_cast<std::streamoff>(off));
                in.read(bytes.data(), size);
                Check(bool(in), "Cannot read game container");
                return bytes;
            };
            for (const ContainerEntry & entry : ContainerEntries(length, read))
            {
                std::string header;
                for (std::vector<const SourceFile *>::iterator it = pending.begin(); it != pending.end();)
                {
                    if ((*it)->size != entry.size) { ++it; continue; }
                    if (header.empty()) header = Hash(read(entry.offset, std::min<uint64_t>(entry.size, 4096)), timings);
                    if (header != (*it)->header) {
                        alternatives[(*it)->name].push_back({path, entry.offset, entry.size});
                        ++it;
                        continue;
                    }
                    found[(*it)->name] = {path, entry.offset, entry.size};
                    it = pending.erase(it);
                }
            }
        }
        catch (const std::exception &) { /* Not a readable plaintext container. */ }
    }
    for (const SourceFile* source : pending) {
        const std::vector<ContentProbe>& choices = probes.try_emplace(source->name).first->second;
        for (const ContentLocation& candidate : alternatives[source->name]) {
            Check(!progress || progress(0, 1), "Shader profile operation cancelled");
            // The running game has one content of this size: it needs no probe to be worth reading.
            bool matched = choices.empty() && candidate.open;
            for (const ContentProbe& probe : choices) {
                try { matched = MatchesContentProbe(candidate, probe, timings); }
                catch (const std::runtime_error&) { matched = false; }
                if (matched) break;
            }
            if (matched) {
                found[source->name] = candidate;
                break;
            }
        }
    }
    return found;
}
struct Pending
{
    Recipe recipe;
    std::vector<uint32_t> ids;
    std::string content; // identity inputs after the context
};
// Same for a recipe whichever profile carries it, given the version it is used as.
std::string RecipeIdentity(const std::string & context, const std::string & content)
{
    Writer identity;
    identity.Text("nxshader-recipe-v3"); // Fixed: recipes already imported keep their identity.
    identity.Text(context);
    identity.bytes += content;
    return ResourceSha256(identity.bytes);
}
// Every table of a profile, checked and cross-referenced, before any local file is read.
struct Parsed
{
    std::string label, revision, note, source_context;
    bool full_game{};
    std::vector<GameVersion> versions; // One per context, in table order.
    std::vector<SourceFile> source_files;
    std::vector<Resource> resources;
    std::vector<Program> programs;
    std::vector<Env> envs;
    std::vector<Pending> pending;
    size_t unresolved{};
    // The searches of the whole game the recipes never drawn come from, by version; method 0 without one.
    uint64_t search_method{};
    std::map<std::string, std::vector<uint8_t>, std::less<>> searches; // the likelihood of each of pending, or NotOfVersion
    bool Searched(size_t recipe) const { return search_method && pending[recipe].recipe.synthetic && !pending[recipe].recipe.played; }
};
std::vector<SourceFile> ReadSourceFiles(Reader & in, std::set<std::string> & names)
{
    std::vector<SourceFile> files;
    const size_t count = in.Count(1024);
    for (size_t i = 0; i < count; ++i)
    {
        SourceFile file{in.Text(), in.Var(), in.Hash()};
        Check(ValidResourceName(file.name) && names.insert(file.name).second, "Invalid source file name");
        files.push_back(std::move(file));
    }
    return files;
}
std::vector<Resource> ReadResources(Reader & in, const std::set<std::string> & source_names)
{
    const size_t resource_count = in.Count(65536);
    std::vector<Resource> resources;
    resources.reserve(resource_count);
    size_t total_spans{};
    for (size_t i = 0; i < resource_count; ++i)
    {
        Resource r;
        r.kind = in.Word();
        Check(r.kind < Encodings.size(), "Compact resource kind");
        if (!Spanned(r.kind))
        {
            r.file = in.Text();
            Check(r.kind == GameFile ? ValidProfileText(r.file, 4096) && !r.file.empty() : source_names.contains(r.file), "Compact resource outside the game contents");
        }
        if (r.kind == 1 || r.kind == 2 || r.kind == 5)
        {
            r.offset = in.Var();
            r.size = in.Var();
        }
        if (r.kind == 2)
        {
            r.decoded_size = in.Var();
            r.hash = in.Hash();
            r.segment_hash = in.Hash();
        }
        if (Spanned(r.kind))
        {
            r.size = in.Var();
            r.hash = in.Hash();
            const size_t count = in.Count(65536);
            total_spans += count;
            Check(total_spans <= 1000000, "Compact span budget");
            for (size_t n = 0; n < count; ++n)
                r.spans.push_back({in.Text(), in.Var(), in.Var()});
            uint64_t span_bytes{};
            for (const Span & span : r.spans)
            {
                Check(source_names.contains(span.file) && span.size <= r.size - span_bytes && span.offset <= UINT64_MAX - span.size,
                      "Invalid compact span");
                span_bytes += span.size;
            }
            Check(span_bytes == r.size, "Incomplete compact spans");
        }
        if (Zstd(r.kind))
        {
            r.decoded_size = in.Var();
            r.dictionary = in.Var();
            if (r.dictionary)
            {
                // Dictionaries come first and have none of their own.
                Check(r.dictionary <= i, "Compact dictionary resource");
                const Resource & source = resources[r.dictionary - 1];
                Check(Zstd(source.kind) && !source.dictionary, "Compact dictionary resource");
                r.dictionary_offset = in.Var();
                r.dictionary_size = in.Var();
                r.dictionary_hash = in.Hash();
                Check(r.dictionary_size && r.dictionary_size <= MaxZstdDictionary && r.dictionary_offset <= source.decoded_size &&
                          r.dictionary_size <= source.decoded_size - r.dictionary_offset,
                      "Compact dictionary bounds");
            }
        }
        Check(r.size <= MaxDecodedResource && r.decoded_size <= MaxDecodedResource, "Compact decoded limit");
        Check(r.offset <= UINT64_MAX - r.size, "Compact resource offset overflow");
        resources.push_back(std::move(r));
    }
    return resources;
}
void CheckLocator(const std::vector<Resource> & resources, const Program & p, const Locator & l)
{
    Check(l.resource < resources.size(), "Compact program bounds");
    for (const Locator & other : p.locators)
        Check(other.resource != l.resource || other.offset != l.offset, "Duplicate compact locator");
    const Resource & resource = resources[l.resource];
    Check(l.offset <= UINT64_MAX - p.size, "Compact program offset overflow");
    if (resource.kind == GameFile) Check(l.offset == 0, "Compact program offset in a searched file");
    if (resource.kind != 0)
        Check(l.offset <= MaxDecodedResource && p.size <= MaxDecodedResource - l.offset, "Compact program resource bounds");
    if (resource.kind == 2 || resource.kind == 3 || Zstd(resource.kind))
    {
        const uint64_t limit = resource.kind == 3 ? resource.size : resource.decoded_size;
        Check(l.offset <= limit && p.size <= limit - l.offset, "Compact program resource range");
    }
}
// The read range always starts at the program and covers it: derived, not stored.
void CheckEnvironment(Env & env, const std::vector<Program> & programs)
{
    Check(env.program < programs.size(), "Compact environment program");
    const uint64_t start = env.fields[StartAddress], size = programs[env.program].size;
    Check(size >= 8 && start + size - 8 <= UINT32_MAX, "Compact environment bounds");
    env.fields[ReadLowest] = env.fields[StartAddress];
    env.fields[ReadHighest] = static_cast<uint32_t>(start + size - 8);
    Check(env.fields[6] <= 6, "Compact stage");
    Check(env.fields[6] == 5 || size >= 80, "Compact graphics header size");
}
// Recipe sizes the environments also answer must agree with them.
void CheckRecipeSizes(const Recipe & r, const std::vector<Env> & envs, const std::vector<uint32_t> & ids)
{
    if (r.compute)
    {
        const Env & env = envs[ids.front()];
        Check(env.workgroup == r.workgroup_size && env.shared == r.shared_memory_size, "Compute recipe/environment dimensions mismatch");
    }
    for (const uint32_t id : ids)
    {
        const Env & env = envs[id];
        const uint64_t slot = r.compute ? 0 : GraphicsSlot(env.fields[6]);
        for (const auto & [key, value] : env.maps[2])
        {
            const uint64_t bank = key >> 32;
            if (static_cast<uint32_t>(key) == UINT32_MAX && bank < (r.compute ? 8U : 18U))
            {
                const uint32_t size = r.compute ? r.compute_cbuf_sizes[bank] : r.cbuf_sizes[slot <= 1 ? 0 : slot - 1][bank];
                Check(value == size, "Recipe constant buffer size mismatch");
            }
            if (r.compute && key == TextureTableKey) Check(value == r.texture_table_size, "Recipe texture table size mismatch");
            if (!r.compute && key == PoolTexturesKey) Check(value == r.texture_pool[0], "Recipe texture pool mismatch");
            if (!r.compute && key == PoolSamplersKey) Check(value == r.texture_pool[1], "Recipe sampler pool mismatch");
        }
    }
}
// Identity holds semantic compilation inputs only, never table indices, physical
// locators, compression, labels or the community revision's digest.
void Identify(Parsed & parsed)
{
    std::vector<std::string> environment_identities;
    environment_identities.reserve(parsed.envs.size());
    for (const Env & env : parsed.envs)
    {
        Writer identity;
        const Program & program = parsed.programs[env.program];
        identity.bytes += program.sha;
        identity.Fixed(program.size, 8);
        identity.Words(env.fields);
        for (std::vector<std::pair<uint64_t, uint32_t>> map : env.maps)
        {
            std::sort(map.begin(), map.end());
            identity.Var(map.size());
            for (const auto & [key, value] : map)
            {
                identity.Fixed(key, 8);
                identity.Fixed(value, 4);
            }
        }
        identity.Words(env.workgroup);
        identity.Fixed(env.shared, 4);
        identity.Words(env.passthrough);
        environment_identities.push_back(std::move(identity.bytes));
    }
    for (Pending & p : parsed.pending)
    {
        Writer identity;
        identity.Var(p.recipe.compute);
        identity.Words(p.recipe.guest_words);
        for (const std::array<uint32_t, 18> & sizes : p.recipe.cbuf_sizes)
            identity.Words(sizes);
        identity.Words(p.recipe.texture_pool);
        identity.Fixed(p.recipe.shared_memory_size, 4);
        identity.Words(p.recipe.workgroup_size);
        identity.Words(p.recipe.compute_cbuf_sizes);
        identity.Fixed(p.recipe.texture_table_size, 4);
        for (uint32_t id : p.ids)
            identity.bytes += environment_identities[id];
        p.content = std::move(identity.bytes);
        p.recipe.identity = RecipeIdentity(p.recipe.source_context, p.content);
    }
}
void ReadSection(const std::map<uint32_t, std::string_view> & sections, uint32_t tag, const std::function<void(Reader &)> & read)
{
    Reader body{sections.at(tag)};
    read(body);
    Check(body.pos == body.data.size(), "Trailing section bytes");
}
GuestState::Registers ReadRegisters(Reader & in)
{
    GuestState::Registers registers(in.Count(GuestState::RegisterCount + 2));
    for (size_t i = 0; i < registers.size(); ++i)
    {
        const uint64_t gap = in.Var();
        const uint64_t key = i ? uint64_t{registers[i - 1].first} + 1 + gap : gap;
        Check(key <= GuestState::EngineHintKey, "Invalid guest state register");
        registers[i] = {static_cast<uint32_t>(key), in.Word()};
    }
    return registers;
}
void ReadBankSizes(Reader & in, std::span<uint32_t> banks)
{
    const uint64_t mask = in.Var();
    Check(mask < (uint64_t{1} << banks.size()), "Invalid constant buffer sizes");
    for (size_t bank = 0; bank < banks.size(); ++bank)
        if (mask >> bank & 1)
        {
            banks[bank] = in.Word();
            Check(banks[bank] != 0, "Invalid constant buffer sizes");
        }
}
// A directory of tagged sections, then their bodies.
Parsed Parse(std::string_view payload, uint64_t title_id, bool retain_guest_registers = false)
{
    Parsed parsed;
    Reader in{payload};
    std::map<uint32_t, std::string_view> sections;
    {
        const size_t count = in.Count(64);
        std::vector<std::tuple<uint32_t, bool, uint64_t>> directory;
        std::set<uint32_t> tags;
        for (size_t i = 0; i < count; ++i)
        {
            const uint32_t tag = static_cast<uint32_t>(in.Fixed(4));
            const uint64_t flags = in.Var();
            const uint64_t size = in.Var();
            Check(flags <= SectionRequired && tags.insert(tag).second, "Invalid shader file section");
            directory.emplace_back(tag, flags & SectionRequired, size);
        }
        for (const auto & [tag, required, size] : directory)
        {
            Check(size <= payload.size() - in.pos, "Truncated shader file section");
            const std::string_view body = in.Take(static_cast<size_t>(size));
            if (std::find(RequiredSections.begin(), RequiredSections.end(), tag) != RequiredSections.end() || tag == SearchSection)
                sections.emplace(tag, body);
            else
                // A section this version does not know: skipped, unless it changes how the file is read.
                Check(!required, "Shader file made by a newer version");
        }
        Check(in.pos == payload.size(), "Trailing compact bytes");
        for (const uint32_t tag : RequiredSections)
            Check(sections.contains(tag), "Missing shader file section");
    }
    ReadSection(sections, MetaSection, [&](Reader & in) {
        Check(in.Fixed(8) == title_id, "Shader file for a different game");
        parsed.label = in.Text();
        parsed.revision = in.Text(MaxRevision);
        parsed.note = in.Text(MaxNote);
        Check(ValidProfileText(parsed.label, 4096) && ValidProfileText(parsed.revision, MaxRevision) &&
                  ValidProfileText(parsed.note, MaxNote),
              "Invalid profile description");
        const uint64_t flags = in.Var();
        Check(flags <= 1, "Unknown profile flags");
        parsed.full_game = flags & 1;
    });
    std::set<std::string> source_names;
    ReadSection(sections, SourceSection, [&](Reader & in) { parsed.source_files = ReadSourceFiles(in, source_names); });
    std::vector<std::string> contexts;
    ReadSection(sections, ContextSection, [&](Reader & in) {
        const size_t count = in.Count(65536);
        std::set<std::string> distinct;
        for (size_t i = 0; i < count; ++i)
        {
            GameVersion version{in.Hash(), in.Text(MaxVersionText), in.Text(MaxVersionText)};
            Check(distinct.insert(version.context).second, "Duplicate profile context");
            Check(ValidProfileText(version.base, MaxVersionText) && ValidProfileText(version.update, MaxVersionText), "Invalid profile version");
            contexts.push_back(version.context);
            parsed.versions.push_back(std::move(version));
        }
        const uint64_t index = in.Var();
        Check(index <= contexts.size(), "Invalid profile context");
        parsed.source_context = index ? contexts[index - 1] : std::string{};
    });
    ReadSection(sections, ResourceSection, [&](Reader & in) { parsed.resources = ReadResources(in, source_names); });
    const std::vector<Resource> & resources = parsed.resources;
    std::vector<Program> & programs = parsed.programs;
    ReadSection(sections, ProgramSection, [&](Reader & in) {
        const size_t count = in.Count(ProfileLimits{}.programs);
        programs.reserve(count);
        std::set<std::string> identities;
        std::map<uint32_t, uint64_t> ends;
        size_t code_budget{};
        for (size_t i = 0; i < count; ++i)
        {
            Program p;
            const uint64_t words = in.Var();
            Check(words && words <= 1024 * 1024 / 8, "Compact program bounds");
            p.size = words * 8;
            p.sha = std::string(in.Take(ProgramIdentityBytes));
            Check(identities.insert(p.sha).second, "Two programs share one SHA-256");
            const size_t locator_count = in.Count(MaxProgramLocators);
            Check(locator_count != 0, "Compact program without locator");
            for (size_t n = 0; n < locator_count; ++n)
            {
                Locator l;
                l.resource = in.Word();
                uint64_t & end = ends[l.resource];
                const int64_t delta = UnZigZag(in.Var());
                Check(delta >= 0 ? static_cast<uint64_t>(delta) <= UINT64_MAX - end : static_cast<uint64_t>(-(delta + 1)) < end,
                      "Compact program offset overflow");
                l.offset = end + static_cast<uint64_t>(delta);
                CheckLocator(resources, p, l);
                if (resources[l.resource].kind != GameFile) end = l.offset + p.size;
                p.locators.push_back(l);
            }
            code_budget += p.size;
            Check(code_budget <= ProfileLimits{}.code_bytes, "Compact code budget");
            programs.push_back(std::move(p));
        }
    });
    std::vector<Env> & envs = parsed.envs;
    ReadSection(sections, EnvironmentSection, [&](Reader & in) {
        const size_t count = in.Count(ProfileLimits{}.environments);
        envs.resize(count);
        uint64_t program{};
        size_t map_budget{};
        for (Env & env : envs)
        {
            program += in.Var();
            Check(program < programs.size(), "Compact environment program");
            env.program = static_cast<uint32_t>(program);
            const uint64_t stage = in.Var();
            Check(stage < EmulatorStage.size(), "Compact stage");
            env.fields[6] = EmulatorStage[stage];
            const std::vector<FactEntry> facts = ReadFacts(in, 65536);
            map_budget += facts.size();
            Check(map_budget <= ProfileLimits{}.map_entries, "Compact map budget");
            for (const FactEntry & fact : facts)
                Apply(env, fact);
            for (std::vector<std::pair<uint64_t, uint32_t>> & map : env.maps)
                std::sort(map.begin(), map.end());
            CheckEnvironment(env, programs);
        }
    });
    std::vector<std::vector<uint32_t>> states;
    std::vector<std::shared_ptr<const GuestState::Registers>> register_states;
    size_t register_bytes{};
    ReadSection(sections, StateSection, [&](Reader & in) {
        const GuestState::Registers base = ReadRegisters(in);
        const size_t count = in.Count(ProfileLimits{}.recipes);
        states.reserve(count);
        GuestState::Registers state;
        for (size_t i = 0; i < count; ++i)
        {
            const GuestState::Registers patch = ReadRegisters(in);
            state.clear();
            size_t a{}, b{};
            while (a < base.size() || b < patch.size())
            {
                if (b == patch.size() || (a < base.size() && base[a].first < patch[b].first))
                    state.push_back(base[a++]);
                else
                {
                    if (a < base.size() && base[a].first == patch[b].first) ++a;
                    state.push_back(patch[b++]);
                }
                if (!state.back().second) state.pop_back();
            }
            std::optional<std::vector<uint32_t>> words = GuestState::ToWords(state);
            Check(words.has_value(), "Invalid guest state");
            states.push_back(std::move(*words));
            if (retain_guest_registers) {
                register_bytes += state.size() * sizeof(GuestState::Registers::value_type);
                Check(register_bytes <= MaxProfilePayloadBytes, "Compact guest register budget");
                register_states.push_back(std::make_shared<const GuestState::Registers>(state));
            }
        }
    });
    struct GraphicsBindings
    {
        std::array<std::array<uint32_t, 18>, 5> cbuf_sizes{};
        std::array<uint32_t, 2> texture_pool{};
    };
    struct ComputeBindings
    {
        std::array<uint32_t, 8> cbuf_sizes{};
        uint32_t texture_table_size{};
    };
    std::vector<GraphicsBindings> graphics_bindings;
    std::vector<ComputeBindings> compute_bindings;
    ReadSection(sections, BindingSection, [&](Reader & in) {
        graphics_bindings.resize(in.Count(ProfileLimits{}.recipes));
        for (GraphicsBindings & binding : graphics_bindings)
        {
            for (std::array<uint32_t, 18> & stage : binding.cbuf_sizes)
                ReadBankSizes(in, stage);
            for (uint32_t & n : binding.texture_pool)
                n = in.Word();
        }
        compute_bindings.resize(in.Count(ProfileLimits{}.recipes));
        for (ComputeBindings & binding : compute_bindings)
        {
            ReadBankSizes(in, binding.cbuf_sizes);
            binding.texture_table_size = in.Word();
        }
    });
    ReadSection(sections, RecipeSection, [&](Reader & in) {
        const size_t count = in.Count(ProfileLimits{}.recipes);
        parsed.pending.reserve(count);
        for (size_t i = 0; i < count; ++i)
        {
            Pending p;
            Recipe & r = p.recipe;
            const uint64_t origin = in.Var();
            Check(origin == 0 || origin == 1 || origin == 3, "Unknown recipe origin");
            r.synthetic = origin & 1;
            r.played = origin & 2;
            const size_t context_count = in.Count(contexts.size());
            for (size_t n = 0; n < context_count; ++n)
            {
                const uint64_t index = in.Var();
                Check(index != 0 && index <= contexts.size(), "Invalid profile context");
                Check(std::find(r.source_contexts.begin(), r.source_contexts.end(), contexts[index - 1]) == r.source_contexts.end(),
                      "Duplicate recipe context");
                r.source_contexts.push_back(contexts[index - 1]);
            }
            // Until import chooses, the latest version recorded.
            if (!r.source_contexts.empty()) r.source_context = r.source_contexts.back();
            const uint64_t kind = in.Var();
            Check(kind <= 1, "Compact recipe kind");
            r.compute = kind == 1;
            uint64_t mask = uint64_t{1} << PortableCompute;
            if (!r.compute)
            {
                const uint64_t state = in.Var();
                Check(state < states.size(), "Compact state reference");
                r.guest_words = states[static_cast<size_t>(state)];
                if (retain_guest_registers) r.guest_registers = register_states[static_cast<size_t>(state)];
                mask = in.Var();
                Check(mask && mask < (uint64_t{1} << PortableCompute), "Compact recipe stages");
            }
            const uint64_t binding = in.Var();
            if (r.compute)
            {
                Check(binding < compute_bindings.size(), "Compact binding reference");
                r.compute_cbuf_sizes = compute_bindings[binding].cbuf_sizes;
                r.texture_table_size = compute_bindings[binding].texture_table_size;
            }
            else
            {
                Check(binding < graphics_bindings.size(), "Compact binding reference");
                r.cbuf_sizes = graphics_bindings[binding].cbuf_sizes;
                r.texture_pool = graphics_bindings[binding].texture_pool;
            }
            for (uint32_t stage = 0; stage <= PortableCompute; ++stage)
            {
                if (!(mask >> stage & 1)) continue;
                const uint64_t id = in.Var();
                Check(id < envs.size() && envs[id].fields[6] == EmulatorStage[stage], "Compact environment reference");
                p.ids.push_back(static_cast<uint32_t>(id));
            }
            if (r.compute)
            {
                r.workgroup_size = envs[p.ids.front()].workgroup;
                r.shared_memory_size = envs[p.ids.front()].shared;
            }
            CheckRecipeSizes(r, envs, p.ids);
            parsed.pending.push_back(std::move(p));
        }
    });
    if (sections.contains(SearchSection))
        ReadSection(sections, SearchSection, [&](Reader & in) {
            parsed.search_method = in.Var();
            const uint64_t versions = in.Var();
            Check(parsed.search_method && versions && versions <= contexts.size(), "Invalid search of the game");
            for (uint64_t version = 0; version < versions; ++version)
            {
                const uint64_t index = in.Var();
                Check(index && index <= contexts.size(), "Invalid search of the game");
                const auto [search, added] = parsed.searches.try_emplace(contexts[index - 1]);
                Check(added, "Two searches of one version");
                search->second.reserve(parsed.pending.size());
                for (size_t i = 0; i < parsed.pending.size(); ++i)
                {
                    const uint64_t likelihood = parsed.Searched(i) ? in.Var() : NotOfVersion;
                    Check(likelihood <= NotOfVersion, "Invalid recipe likelihood");
                    search->second.push_back(static_cast<uint8_t>(likelihood));
                }
            }
        });
    Identify(parsed);
    return parsed;
}
// Runs independent jobs on a few threads with at most Budget bytes in flight,
// unless one job alone needs more. Progress and cancellation stay on the
// calling thread; the first exception of a job is rethrown after all stop.
void RunBounded(size_t count, const std::vector<uint64_t>& footprints, const ResourceProgress& progress,
                const std::function<void(size_t)>& job)
{
    constexpr uint64_t Budget = 768ULL << 20;
    const size_t threads = std::min<size_t>({count, std::max<size_t>(1, std::thread::hardware_concurrency()), 4});
    std::mutex mutex;
    std::condition_variable changed;
    size_t next{}, done{}, running{};
    uint64_t in_flight{};
    bool stop{}, cancelled{};
    std::exception_ptr failure;
    const auto worker = [&] {
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [&] { return stop || next == count || running == 0 || in_flight + footprints[next] <= Budget; });
            if (stop || next == count) return;
            const size_t index = next++;
            ++running;
            in_flight += footprints[index];
            lock.unlock();
            std::exception_ptr error;
            try { job(index); } catch (...) { error = std::current_exception(); }
            lock.lock();
            --running;
            in_flight -= footprints[index];
            ++done;
            if (error && !failure) { failure = error; stop = true; }
            changed.notify_all();
        }
    };
    std::vector<std::thread> pool;
    try {
        for (size_t i = 0; i < threads; ++i) pool.emplace_back(worker);
    } catch (const std::system_error&) { /* Fewer threads; at least the caller works. */ }
    if (pool.empty()) worker();
    {
        std::unique_lock lock(mutex);
        for (size_t reported = SIZE_MAX; ; ) {
            if (done != reported && !stop) {
                reported = done;
                lock.unlock();
                const bool keep = !progress || progress(reported, count);
                lock.lock();
                if (!keep) { stop = cancelled = true; changed.notify_all(); }
            }
            if (done == count || (stop && running == 0)) break;
            changed.wait(lock, [&] { return done != reported || done == count || (stop && running == 0); });
        }
    }
    for (std::thread& thread : pool) thread.join();
    if (failure) std::rethrow_exception(failure);
    Check(!cancelled, "Shader profile operation cancelled");
}
// The emulator hash of program bytes: what the shader cache names a program by.
void AddNeededFiles(std::set<std::string> & needed, const Resource & resource)
{
    if (!Spanned(resource.kind) && resource.kind != GameFile) needed.insert(resource.file);
    for (const Span & span : resource.spans)
        needed.insert(span.file);
}
using DictionaryKey = std::tuple<uint64_t, uint64_t, uint64_t, std::string>; // resource + 1, offset, size, SHA-256
DictionaryKey DictionaryKeyOf(const Resource & r)
{
    return DictionaryKey{r.dictionary, r.dictionary_offset, r.dictionary_size, r.dictionary_hash};
}
struct LoadedPrograms
{
    std::vector<std::shared_ptr<const std::string>> codes; // Null: not available.
    size_t missing_resources{}, incompatible_resources{}, groups{};
};
// Reads and verifies the needed programs from the game, or from programs already
// in memory. Every byte loaded is checked against the program's identity.
LoadedPrograms LoadPrograms(Parsed & parsed, const std::set<size_t> & needed_programs, const std::filesystem::path & root, uint64_t title_id,
                            Timing::Metrics * timings, const ResourceProgress & progress, const ProgramMap * existing_programs, const GameContents * game = nullptr)
{
    const std::vector<SourceFile> & source_files = parsed.source_files;
    std::vector<Resource> & resources = parsed.resources;
    const std::vector<Program> & programs = parsed.programs;
    LoadedPrograms loaded;
    std::vector<std::shared_ptr<const std::string>> & codes = loaded.codes;
    codes.resize(programs.size());
    std::vector<size_t> unresolved_programs;
    for (size_t id : needed_programs)
    {
        if (existing_programs)
        {
            const ProgramMap::const_iterator found = existing_programs->find(programs[id].sha);
            if (found != existing_programs->end() && found->second && Verify(*found->second, programs[id], timings)) codes[id] = found->second;
        }
        if (!codes[id]) unresolved_programs.push_back(id);
    }
    if (unresolved_programs.empty()) return loaded;
    // Every resource a pass may read, for the alias search and the progress total.
    std::set<size_t> candidate_resources;
    for (size_t id : unresolved_programs)
        for (const Locator & locator : programs[id].locators)
            candidate_resources.insert(locator.resource);
    // Find the NCAs these resources name, in whichever containers hold them, then
    // still verify every requested program/resource. No guessed shader is accepted.
    ContentMap contents;
    {
        std::set<std::string> needed;
        for (const size_t rid : candidate_resources)
        {
            AddNeededFiles(needed, resources[rid]);
            if (resources[rid].dictionary) AddNeededFiles(needed, resources[resources[rid].dictionary - 1]);
        }
        contents = LocateContents(root, title_id, source_files, needed, timings,
                                  progress ? ResourceProgress([&](size_t, size_t) { return progress(0, candidate_resources.size()); })
                                           : ResourceProgress{},
                                  MakeContentProbes(resources, programs, unresolved_programs), game);
    }
    Timing::Timer resources_timer(timings, Timing::Phase::ResourceTotal);
    // Zstd dictionaries load once, before the resources that use them. One that
    // cannot load makes only those resources unavailable.
    struct LoadedDictionary
    {
        std::shared_ptr<const ZstdDictionary> value;
        bool missing{};
    };
    std::map<DictionaryKey, LoadedDictionary> dictionaries;
    for (const size_t rid : candidate_resources)
        if (resources[rid].dictionary) dictionaries.try_emplace(DictionaryKeyOf(resources[rid]));
    {
        uint64_t source{};
        std::string decoded;
        bool source_missing{};
        for (auto & [key, dictionary] : dictionaries)
        {
            const auto & [resource, offset, size, hash] = key;
            try
            {
                if (resource != source)
                {
                    source = resource;
                    decoded.clear();
                    source_missing = false;
                    decoded = ZstdBytes(contents, resources[resource - 1], nullptr, timings);
                }
                Check(decoded.size() == resources[resource - 1].decoded_size, "Compact dictionary resource unavailable");
                const std::string_view bytes = std::string_view(decoded).substr(offset, size);
                Check(Hash(bytes, timings) == hash, "Compact dictionary fingerprint mismatch");
                dictionary.value = std::make_shared<const ZstdDictionary>(bytes);
            }
            catch (const std::filesystem::filesystem_error & error)
            {
                source_missing = error.code() == std::errc::no_such_file_or_directory;
                dictionary.missing = source_missing;
            }
            catch (const std::runtime_error &)
            {
                dictionary.missing = source_missing;
            }
        }
    }
    const auto resource_dictionary = [&](const Resource & r) -> const ZstdDictionary * {
        if (!r.dictionary) return nullptr;
        const LoadedDictionary & entry = dictionaries.at(DictionaryKeyOf(r));
        if (entry.missing)
            throw std::filesystem::filesystem_error("Game content not found", std::make_error_code(std::errc::no_such_file_or_directory));
        Check(entry.value != nullptr, "Compact dictionary unavailable");
        return entry.value.get();
    };
    using Request = std::pair<size_t, uint64_t>; // program, offset
    struct Job
    {
        size_t resource;
        std::vector<Request> requests;
        std::vector<size_t> missing, incompatible; // programs this job failed to load
    };
    std::vector<Job> finished;
    // Pass n tries the n-th locator of the programs still unresolved, so a program
    // shared by several game versions loads from whichever version is installed.
    for (size_t pass = 0; pass < MaxProgramLocators && !unresolved_programs.empty(); ++pass)
    {
        std::map<size_t, std::vector<Request>> groups;
        for (size_t id : unresolved_programs)
            if (pass < programs[id].locators.size() && resources[programs[id].locators[pass].resource].kind != GameFile)
                groups[programs[id].locators[pass].resource].emplace_back(id, programs[id].locators[pass].offset);
        if (groups.empty()) continue;
        // Groups are independent: each reads and decodes its own resource and fills
        // only its own programs. Largest first, so the longest decode starts first.
        std::vector<Job> jobs;
        std::vector<uint64_t> footprints;
        for (auto & [rid, requests] : groups)
        {
            const Resource & resource = resources[rid];
            // Raw bytes plus the decoded copy; Yaz0 decodes up to the last requested program.
            uint64_t prefix{};
            for (const auto & [id, offset] : requests)
                prefix = std::max(prefix, offset + programs[id].size);
            footprints.push_back(resource.kind == 0 ? 0
                                                    : resource.size + (resource.kind == 2 || Zstd(resource.kind) ? resource.decoded_size
                                                                       : resource.kind == 3                     ? 0
                                                                                                                : prefix));
            jobs.push_back({rid, std::move(requests), {}, {}});
        }
        {
            std::vector<size_t> order(jobs.size());
            std::iota(order.begin(), order.end(), size_t{});
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return footprints[a] > footprints[b]; });
            std::vector<Job> sorted_jobs;
            std::vector<uint64_t> sorted_footprints;
            for (const size_t i : order)
            {
                sorted_jobs.push_back(std::move(jobs[i]));
                sorted_footprints.push_back(footprints[i]);
            }
            jobs = std::move(sorted_jobs);
            footprints = std::move(sorted_footprints);
        }
        const size_t base = finished.size();
        const size_t total = std::max(candidate_resources.size(), base + jobs.size());
        const ResourceProgress pass_progress =
            progress ? ResourceProgress([&](size_t done, size_t) { return progress(base + done, total); }) : ResourceProgress{};
        RunBounded(jobs.size(), footprints, pass_progress, [&](size_t index) {
            Job & job = jobs[index];
            const Resource & resource = resources[job.resource];
            const auto unavailable = [&](bool missing, size_t id) { (missing ? job.missing : job.incompatible).push_back(id); };
            const auto all_unavailable = [&](bool missing) {
                for (const auto & [id, offset] : job.requests)
                    if (!codes[id]) unavailable(missing, id);
            };
            if (resource.kind == 0)
            {
                try
                {
                    // Open the NCA's container once, then validate each requested
                    // range independently so a truncated tail cannot discard
                    // otherwise useful programs from the same content.
                    const ContentLocation & content = Locate(contents, resource.file);
                    const uint64_t length = content.size;
                    ContentInput input;
                    input.Open(content);
                    std::vector<Request> ordered;
                    for (const Request & request : job.requests)
                    {
                        const auto [id, offset] = request;
                        if (offset > length || programs[id].size > length - offset)
                            unavailable(false, id);
                        else
                            ordered.push_back(request);
                    }
                    std::stable_sort(ordered.begin(), ordered.end(), [](const Request & a, const Request & b) { return a.second < b.second; });
                    const auto accept = [&](size_t id, std::string_view bytes) {
                        if (!Verify(bytes, programs[id], timings))
                        {
                            unavailable(false, id);
                            return;
                        }
                        codes[id] = std::make_shared<const std::string>(bytes);
                    };
                    for (size_t first = 0; first < ordered.size();)
                    {
                        const uint64_t begin = ordered[first].second;
                        uint64_t end = begin + programs[ordered[first].first].size;
                        size_t last = first + 1;
                        while (last < ordered.size())
                        {
                            const auto [id, offset] = ordered[last];
                            const uint64_t next_end = std::max(end, offset + programs[id].size);
                            if ((offset > end && offset - end > ReadBatchGap) || next_end - begin > ReadBatchBytes) break;
                            end = next_end;
                            ++last;
                        }
                        bool read{};
                        std::string batch(static_cast<size_t>(end - begin), '\0');
                        try
                        {
                            ReadInto(input, content.offset + begin, std::span(batch), timings);
                            read = true;
                        }
                        catch (const std::runtime_error &)
                        {
                            // A short or failed combined read must not discard
                            // independently readable shaders from that batch.
                        }
                        for (size_t i = first; i < last; ++i)
                        {
                            const auto [id, offset] = ordered[i];
                            if (read)
                                accept(id, std::string_view(batch).substr(offset - begin, programs[id].size));
                            else
                                try
                                {
                                    std::string code(static_cast<size_t>(programs[id].size), '\0');
                                    ReadInto(input, content.offset + offset, std::span(code), timings);
                                    accept(id, code);
                                }
                                catch (const std::runtime_error &)
                                {
                                    unavailable(false, id);
                                }
                        }
                        first = last;
                    }
                }
                catch (const std::filesystem::filesystem_error & error)
                {
                    all_unavailable(error.code() == std::errc::no_such_file_or_directory);
                }
                catch (const std::runtime_error &)
                {
                    all_unavailable(false);
                }
            }
            else
            {
                try
                {
                    size_t prefix{};
                    for (const auto & [id, offset] : job.requests)
                        prefix = std::max(prefix, static_cast<size_t>(offset + programs[id].size));
                    std::string decoded;
                    if (resource.kind == 1 || resource.kind == 4)
                        decoded = Yaz0Programs(contents, resource, prefix, timings);
                    else if (Zstd(resource.kind))
                        decoded = ZstdBytes(contents, resource, resource_dictionary(resource), timings);
                    else
                    {
                        std::string raw = resource.kind >= 3 ? SpanBytes(contents, resource, timings)
                                                      : Bytes(contents, resource.file, resource.offset, resource.size, timings);
                        if (resource.kind >= 2) Check(Hash(raw, timings) == resource.hash, "Compact resource fingerprint mismatch");
                        decoded = Timing::Measure(timings, Timing::Phase::ResourceDecompression,
                                                  [&] { return resource.kind == 2 ? DecodeLz4(raw, resource.decoded_size) : std::move(raw); });
                    }
                    if (timings) timings->Add(Timing::Counter::ResourceDecodedBytes, decoded.size());
                    if (resource.kind == 2) Check(Hash(decoded, timings) == resource.segment_hash, "Compact NSO fingerprint mismatch");
                    for (const auto & [id, offset] : job.requests)
                    {
                        const Program & p = programs[id];
                        if (offset > decoded.size() || p.size > decoded.size() - offset)
                        {
                            job.incompatible.push_back(id);
                            continue;
                        }
                        std::string code = decoded.substr(offset, p.size);
                        if (!Verify(code, p, timings))
                        {
                            job.incompatible.push_back(id);
                            continue;
                        }
                        codes[id] = std::make_shared<const std::string>(std::move(code));
                    }
                }
                catch (const std::filesystem::filesystem_error & error)
                {
                    all_unavailable(error.code() == std::errc::no_such_file_or_directory);
                }
                catch (const std::runtime_error &)
                {
                    all_unavailable(false);
                }
            }
        });
        std::erase_if(unresolved_programs, [&](size_t id) { return codes[id] != nullptr; });
        std::move(jobs.begin(), jobs.end(), std::back_inserter(finished));
    }
    if (progress) Check(progress(finished.size(), finished.size()), "Shader profile operation cancelled");
    // A resource counts as missing or incompatible only when a program it should
    // have provided stayed unresolved: another version's locator is not a failure.
    const std::set<size_t> unresolved(unresolved_programs.begin(), unresolved_programs.end());
    const auto lost = [&](const std::vector<size_t> & ids) {
        return std::any_of(ids.begin(), ids.end(), [&](size_t id) { return unresolved.contains(id); });
    };
    for (const Job & job : finished)
    {
        loaded.missing_resources += lost(job.missing);
        loaded.incompatible_resources += lost(job.incompatible);
    }
    loaded.groups = finished.size();
    return loaded;
}
} // namespace
static std::vector<Recipe> ReadCompactImpl(std::string_view payload, const std::filesystem::path & root, uint64_t title_id, size_t * unresolved_count,
                                           Timing::Metrics * timings, const ResourceProgress & progress, ImportReport * report,
                                           std::string_view target_context, const std::set<std::string> * existing_recipes,
                                           const ProgramMap * existing_programs, bool allow_cross_version,
                                           const MissingProgramResolver& find_missing, bool retain_guest_registers, bool leave_searched)
{
    Timing::Timer schema_timer(timings, Timing::Phase::SchemaAndLocators);
    Parsed parsed = Parse(payload, title_id, retain_guest_registers);
    std::vector<Program> & programs = parsed.programs;
    const std::vector<Env> & envs = parsed.envs;
    std::vector<Pending> & pending = parsed.pending;
    size_t total_environment_bytes{};
    if (unresolved_count) *unresolved_count = 0;
    // Parsing and all table references finish before touching local resources.
    schema_timer.Stop();
    ImportReport outcome;
    // Reject only incompatible recipe contexts. A merged community revision can
    // contain recipes from multiple updates without forcing irrelevant reads.
    std::set<size_t> needed_programs;
    // A recipe recorded with the running version is used as such; otherwise as
    // a candidate of the latest other version it was recorded with.
    std::vector<bool> compatible(pending.size());
    for (size_t i = 0; i < pending.size(); ++i)
    {
        Recipe & r = pending[i].recipe;
        const std::vector<std::string> & contexts = r.source_contexts;
        if (target_context.empty())
            compatible[i] = contexts.empty();
        else if (std::find(contexts.begin(), contexts.end(), target_context) != contexts.end())
        {
            r.source_context = std::string(target_context);
            compatible[i] = true;
        }
        else if (allow_cross_version && ValidContext(target_context))
        {
            const std::vector<std::string>::const_reverse_iterator other = std::find_if(contexts.rbegin(), contexts.rend(), [](const std::string & c) { return ValidContext(c); });
            if (other != contexts.rend())
            {
                r.source_context = *other;
                compatible[i] = true;
            }
        }
        if (compatible[i]) r.identity = RecipeIdentity(r.source_context, pending[i].content);
    }
    for (size_t i = 0; i < pending.size(); ++i)
    {
        const Pending & p = pending[i];
        // Those are compiled once, not kept with the recipes of play.
        if (leave_searched && parsed.Searched(i))
        {
            compatible[i] = false;
            ++outcome.searched;
            continue;
        }
        if (!compatible[i])
        {
            ++outcome.skipped;
            ++outcome.incompatible_contexts;
            continue;
        }
        if (existing_recipes && existing_recipes->contains(p.recipe.identity))
        {
            ++outcome.reused;
            outcome.reused_ids.push_back(p.recipe.identity);
            continue;
        }
        for (uint32_t id : p.ids)
            needed_programs.insert(envs[id].program);
    }
    if (needed_programs.empty())
    {
        if (report) *report = outcome;
        if (outcome.reused || outcome.searched) return {};
        throw std::runtime_error("No recipes match the installed base/update identity; export a profile from an identified capture");
    }
    LoadedPrograms loaded = LoadPrograms(parsed, needed_programs, root, title_id, timings, progress, existing_programs);
    std::vector<std::shared_ptr<const std::string>> & codes = loaded.codes;
    if (find_missing) {
        std::set<std::string> missing;
        for (const size_t id : needed_programs)
            if (!codes[id]) missing.insert(programs[id].sha);
        if (!missing.empty()) {
            const ProgramMap recovered = find_missing(missing, progress);
            for (const size_t id : needed_programs) {
                if (codes[id]) continue;
                const ProgramMap::const_iterator found = recovered.find(programs[id].sha);
                if (found != recovered.end() && found->second && Verify(*found->second, programs[id], timings))
                    codes[id] = found->second;
            }
        }
    }
    outcome.missing_resources = loaded.missing_resources;
    outcome.incompatible_resources = loaded.incompatible_resources;
    // Recipes name programs as the shader cache does, by the hash of the bytes it reads.
    for (const size_t id : needed_programs)
        if (codes[id]) programs[id].hash = ProgramHash(*codes[id]);
    Timing::Timer environment_timer(timings, Timing::Phase::EnvironmentAssembly);
    std::vector<SharedShaderBytes> assembled(envs.size());
    size_t env_budget{};
    for (size_t id = 0; id < envs.size(); ++id)
    {
        const Env & env = envs[id];
        if (!codes[env.program]) continue;
        assembled[id] = Environment(env, codes[env.program], timings);
        env_budget += assembled[id].MetadataBytes();
        Check(env_budget <= 512 * 1024 * 1024, "Compact environment budget");
    }
    environment_timer.Stop();
    Timing::Timer recipe_timer(timings, Timing::Phase::RecipeAssembly);
    std::vector<Recipe> result;
    result.reserve(pending.size());
    for (size_t i = 0; i < pending.size(); ++i)
    {
        Pending & p = pending[i];
        if (!compatible[i] || (existing_recipes && existing_recipes->contains(p.recipe.identity))) continue;
        bool available = true;
        for (uint32_t id : p.ids)
            available = available && codes[envs[id].program];
        if (!available)
        {
            ++outcome.skipped;
            continue;
        }
        for (uint32_t id : p.ids)
        {
            total_environment_bytes += sizeof(SharedShaderBytes);
            Check(total_environment_bytes <= 512 * 1024 * 1024, "Compact recipe memory budget");
            p.recipe.environments.push_back(assembled[id]);
            p.recipe.shader_hashes[p.recipe.compute ? 0 : GraphicsSlot(envs[id].fields[6])] = programs[envs[id].program].hash;
        }
        // A synthetic recipe's environments hold no answers a live draw could confirm, so the dependency proof
        // of another context (another version, or ExeFS patches and cheats) cannot pass. They are trusted by
        // their exact pipeline key, as recipes of the running context are.
        p.recipe.requires_validation = !p.recipe.synthetic && p.recipe.source_context != target_context;
        outcome.candidates += p.recipe.requires_validation;
        result.push_back(std::move(p.recipe));
    }
    outcome.accepted = result.size();
    if (report) *report = outcome;
    Check(!result.empty() || outcome.reused || outcome.searched, "No compatible shader recipes: local resources are missing or incompatible");
    if (timings)
    {
        timings->Add(Timing::Counter::Programs, programs.size());
        timings->Add(Timing::Counter::Environments, envs.size());
        timings->Add(Timing::Counter::Recipes, result.size());
        timings->Add(Timing::Counter::ResourceGroups, loaded.groups);
    }
    return result;
}
std::vector<Recipe> ReadCompact(std::string_view payload, const std::filesystem::path & root, uint64_t title_id, size_t * unresolved_count,
                                Timing::Metrics * timings, const ResourceProgress & progress, ImportReport * report, std::string_view target_context,
                                const std::set<std::string> * existing_recipes, const ProgramMap * existing_programs, bool allow_cross_version,
                                const MissingProgramResolver& find_missing, bool retain_guest_registers, bool leave_searched)
{
    return ReadCompactImpl(payload, root, title_id, unresolved_count, timings, progress, report, target_context, existing_recipes,
                           existing_programs, allow_cross_version, find_missing, retain_guest_registers, leave_searched);
}
// The likelihoods of the search of this version, or null.
static const std::vector<uint8_t> * FindSearch(const Parsed & parsed, const GameVersion & version, uint32_t method)
{
    if (parsed.search_method < method || !ValidContext(version.context)) return nullptr;
    const auto same_dump = parsed.searches.find(version.context);
    if (same_dump != parsed.searches.end()) return &same_dump->second;
    if (version.base.empty()) return nullptr;
    for (const GameVersion & held : parsed.versions)
        if (held.base == version.base && held.update == version.update)
            if (const auto search = parsed.searches.find(held.context); search != parsed.searches.end()) return &search->second;
    return nullptr;
}
bool HoldsSearch(std::string_view payload, uint64_t title_id, const GameVersion & version, uint32_t method)
{
    return FindSearch(Parse(payload, title_id), version, method) != nullptr;
}
std::vector<FoundRecipe> ReadSearched(std::string_view payload, const GameContents & game, uint64_t title_id,
                                      const GameVersion & version, uint32_t method, const ResourceProgress & progress)
{
    Parsed parsed = Parse(payload, title_id);
    const std::vector<uint8_t> * search = FindSearch(parsed, version, method);
    if (!search) return {};
    const std::vector<uint8_t> & likelihoods = *search;
    std::set<size_t> needed;
    for (size_t i = 0; i < parsed.pending.size(); ++i)
        if (likelihoods[i] != NotOfVersion)
            for (const uint32_t id : parsed.pending[i].ids) needed.insert(parsed.envs[id].program);
    if (needed.empty()) return {};
    ProgramMap searched;
    std::set<std::string> files;
    for (const size_t id : needed)
        for (const Locator & locator : parsed.programs[id].locators)
            if (const Resource & resource = parsed.resources[locator.resource]; resource.kind == GameFile) files.insert(resource.file);
    if (!files.empty() && game.search) searched = game.search(files, progress);
    const std::vector<std::shared_ptr<const std::string>> codes = LoadPrograms(parsed, needed, game.root, title_id, nullptr, progress, &searched, &game).codes;
    for (const size_t id : needed)
        if (!codes[id]) return {};
    std::vector<SharedShaderBytes> environments(parsed.envs.size());
    std::vector<FoundRecipe> result;
    for (size_t i = 0; i < parsed.pending.size(); ++i)
    {
        if (likelihoods[i] == NotOfVersion) continue;
        Pending & pending = parsed.pending[i];
        for (const uint32_t id : pending.ids)
        {
            const Env & env = parsed.envs[id];
            if (!environments[id].size()) environments[id] = Environment(env, codes[env.program], nullptr);
            pending.recipe.environments.push_back(environments[id]);
            pending.recipe.shader_hashes[pending.recipe.compute ? 0 : GraphicsSlot(env.fields[6])] = ProgramHash(*codes[env.program]);
        }
        pending.recipe.source_context = version.context;
        result.push_back({std::move(pending.recipe), static_cast<Likelihood>(likelihoods[i])});
    }
    return result;
}
std::string ProgramIdentity(std::string_view code)
{
    const std::array<unsigned char, SHA256::DIGEST_SIZE> digest = ResourceDigest(code);
    return std::string(reinterpret_cast<const char *>(digest.data()), ProgramIdentityBytes);
}
std::string ProgramKey(std::string_view code)
{
    return ResourceSha256(code).substr(0, 2 * ProgramIdentityBytes) + std::string(64 - 2 * ProgramIdentityBytes, '0');
}
uint64_t ProgramHash(std::string_view code)
{
    const std::array<uint64_t, 2> candidates = ProgramHashCandidates(code);
    return candidates[1] ? candidates[1] : candidates[0];
}
SharedShaderBytes EnvironmentBytes(const JsonValue & environment, std::shared_ptr<const std::string> program)
{
    const uint64_t size = program->size();
    return Environment(EnvironmentFromJson(environment, 0, size), std::move(program), nullptr);
}
uint64_t ProgramKeyHash(std::string_view key)
{
    Check(key.size() >= 16 && key.substr(0, 16).find_first_not_of("0123456789abcdef") == std::string_view::npos, "Invalid program key");
    return std::stoull(std::string(key.substr(0, 16)), nullptr, 16) | 1;
}
ProfileInspection InspectCompact(std::string_view payload, uint64_t title_id)
{
    const Parsed parsed = Parse(payload, title_id);
    ProfileInspection result;
    std::set<std::string> versions;
    for (const Pending & p : parsed.pending)
    {
        if (p.recipe.compute)
            ++result.compute;
        else
            ++result.graphics;
        versions.insert(p.recipe.source_contexts.begin(), p.recipe.source_contexts.end());
    }
    result.versions = versions.size();
    result.programs = parsed.programs.size();
    result.environments = parsed.envs.size();
    result.label = parsed.label;
    result.revision = parsed.revision;
    result.note = parsed.note;
    result.full_game = parsed.full_game;
    for (const Pending & p : parsed.pending)
    {
        result.synthetic += p.recipe.synthetic;
        result.played += p.recipe.synthetic && p.recipe.played;
    }
    // The versions recipes still use, the exported one last; the others follow
    // the recipe order, which keeps the previous profile's versions first.
    for (const GameVersion & version : parsed.versions)
        if (versions.contains(version.context) && version.context != parsed.source_context) result.targets.push_back(version);
    for (const GameVersion & version : parsed.versions)
        if (version.context == parsed.source_context) result.targets.push_back(version);
    result.primary_context = parsed.source_context;
    if (!parsed.source_context.empty()) versions.insert(parsed.source_context);
    result.contexts.assign(versions.begin(), versions.end());
    return result;
}
namespace
{
JsonValue JsonNumber(uint64_t n)
{
    return n > UINT32_MAX ? JsonValue(std::to_string(n)) : JsonValue(static_cast<uint32_t>(n));
}
JsonValue JsonNumbers(std::span<const uint32_t> values)
{
    JsonValue result(JsonValueType::Array);
    for (uint32_t n : values)
        result.Append(JsonNumber(n));
    return result;
}
JsonValue JsonNumbers(std::span<const uint64_t> values)
{
    JsonValue result(JsonValueType::Array);
    for (uint64_t n : values)
        result.Append(JsonNumber(n));
    return result;
}
JsonValue DescribeResource(const Resource & resource)
{
    JsonValue locator(JsonValueType::Object);
    locator["encoding"] = Encodings[resource.kind];
    if (!Spanned(resource.kind)) locator["file"] = resource.file;
    if (resource.kind == 1 || resource.kind == 2 || resource.kind == 5)
    {
        locator["container_offset"] = JsonNumber(resource.offset);
        locator["container_size"] = JsonNumber(resource.size);
    }
    if (resource.kind == 2 || Zstd(resource.kind)) locator["decoded_size"] = JsonNumber(resource.decoded_size);
    if (resource.kind == 2)
    {
        locator["container_sha256"] = resource.hash;
        locator["segment_sha256"] = resource.segment_hash;
    }
    if (Spanned(resource.kind))
    {
        locator["resource_size"] = JsonNumber(resource.size);
        locator["resource_sha256"] = resource.hash;
        locator["physical_spans"] = JsonValue(JsonValueType::Array);
        for (const Span & span : resource.spans)
        {
            JsonValue entry(JsonValueType::Object);
            entry["file"] = span.file;
            entry["offset"] = JsonNumber(span.offset);
            entry["size"] = JsonNumber(span.size);
            locator["physical_spans"].Append(std::move(entry));
        }
    }
    return locator;
}
// The profile model of parsed tables. keys[program] names each program; an empty
// key is a program that could not be read, and the recipes using it are left out.
JsonValue DecodeParsed(const Parsed & parsed, uint64_t title_id, const std::vector<std::string> & keys)
{
    JsonValue profile(JsonValueType::Object);
    char title[17];
    std::snprintf(title, sizeof(title), "%016llx", static_cast<unsigned long long>(title_id));
    profile["format"] = "nxshader";
    profile["version"] = 2U;
    profile["guest_state_version"] = 1U;
    profile["title_id"] = title;
    profile["content_label"] = parsed.label;
    profile["revision"] = parsed.revision;
    profile["note"] = parsed.note;
    if (parsed.full_game) profile["full_game"] = true;
    profile["versions"] = JsonValue(JsonValueType::Object);
    for (const GameVersion & version : parsed.versions)
    {
        JsonValue & entry = profile["versions"][version.context];
        entry["base"] = version.base;
        entry["update"] = version.update;
    }
    profile["source_context"] = parsed.source_context;
    profile["source_files"] = JsonValue(JsonValueType::Array);
    for (const SourceFile & file : parsed.source_files)
    {
        JsonValue entry(JsonValueType::Object);
        entry["name"] = file.name;
        entry["size"] = JsonNumber(file.size);
        entry["header"] = file.header;
        profile["source_files"].Append(std::move(entry));
    }
    profile["shaders"] = JsonValue(JsonValueType::Object);
    for (size_t id = 0; id < parsed.programs.size(); ++id)
    {
        if (keys[id].empty()) continue;
        const Program & p = parsed.programs[id];
        JsonValue & shader = profile["shaders"][keys[id]];
        shader["size"] = JsonNumber(p.size);
        shader["references"] = JsonValue(JsonValueType::Array);
        for (const Locator & l : p.locators)
        {
            const Resource & resource = parsed.resources[l.resource];
            JsonValue locator = DescribeResource(resource);
            if (resource.dictionary)
            {
                JsonValue dictionary = DescribeResource(parsed.resources[resource.dictionary - 1]);
                dictionary["offset"] = JsonNumber(resource.dictionary_offset);
                dictionary["size"] = JsonNumber(resource.dictionary_size);
                dictionary["sha256"] = resource.dictionary_hash;
                locator["dictionary"] = std::move(dictionary);
            }
            locator["offset"] = JsonNumber(l.offset);
            locator["size"] = JsonNumber(p.size);
            shader["references"].Append(std::move(locator));
        }
    }
    std::vector<std::string> env_ids;
    profile["environments"] = JsonValue(JsonValueType::Object);
    for (const Env & env : parsed.envs)
    {
        if (keys[env.program].empty())
        {
            env_ids.emplace_back();
            continue;
        }
        JsonValue e(JsonValueType::Object);
        e["shader"] = keys[env.program];
        for (size_t i = 0; i < Fields.size(); ++i)
            e[Fields[i]] = JsonNumber(env.fields[i]);
        for (size_t m = 0; m < Maps.size(); ++m)
        {
            e[Maps[m]] = JsonValue(JsonValueType::Array);
            for (const auto & [key, value] : env.maps[m])
            {
                JsonValue pair(JsonValueType::Array);
                pair.Append(JsonNumber(key));
                pair.Append(JsonNumber(value));
                e[Maps[m]].Append(std::move(pair));
            }
        }
        if (env.fields[6] == 5)
        {
            e["workgroup_size"] = JsonNumbers(env.workgroup);
            e["shared_memory_size"] = JsonNumber(env.shared);
        }
        else if (env.fields[6] == 3)
            e["gp_passthrough_mask"] = JsonNumbers(env.passthrough);
        env_ids.push_back(ResourceSha256(Canonical(e)));
        profile["environments"][env_ids.back()] = std::move(e);
    }
    profile["recipes"] = JsonValue(JsonValueType::Array);
    for (const Pending & p : parsed.pending)
    {
        const Recipe & r = p.recipe;
        if (std::any_of(p.ids.begin(), p.ids.end(), [&](uint32_t id) { return env_ids[id].empty(); })) continue;
        // Programs as the model names them: from their key, which recipes share.
        std::array<uint64_t, 6> hashes{};
        for (const uint32_t id : p.ids)
            hashes[r.compute ? 0 : GraphicsSlot(parsed.envs[id].fields[6])] = ProgramKeyHash(keys[parsed.envs[id].program]);
        JsonValue result(JsonValueType::Object);
        result["kind"] = r.compute ? "compute" : "graphics";
        result["source_contexts"] = JsonValue(JsonValueType::Array);
        for (const std::string & context : r.source_contexts)
            result["source_contexts"].Append(context);
        if (r.compute)
        {
            result["shader_hash"] = JsonNumber(hashes[0]);
            result["shared_memory_size"] = JsonNumber(r.shared_memory_size);
            result["workgroup_size"] = JsonNumbers(r.workgroup_size);
            result["cbuf_sizes"] = JsonNumbers(r.compute_cbuf_sizes);
            result["texture_table_size"] = JsonNumber(r.texture_table_size);
        }
        else
        {
            result["guest_words"] = JsonNumbers(r.guest_words);
            result["shader_hashes"] = JsonNumbers(hashes);
            result["cbuf_sizes"] = JsonValue(JsonValueType::Array);
            for (const std::array<uint32_t, 18> & sizes : r.cbuf_sizes)
                result["cbuf_sizes"].Append(JsonNumbers(sizes));
            result["texture_pool"] = JsonNumbers(r.texture_pool);
        }
        result["environments"] = JsonValue(JsonValueType::Array);
        for (const uint32_t id : p.ids)
            result["environments"].Append(env_ids[id]);
        if (r.synthetic) result["synthetic"] = true;
        if (r.played) result["played"] = true;
        profile["recipes"].Append(std::move(result));
    }
    profile["unresolved_recipes"] = JsonValue(JsonValueType::Array);
    return profile;
}
std::string Hex(std::string_view bytes)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (const unsigned char c : bytes)
    {
        result += digits[c >> 4];
        result += digits[c & 15];
    }
    return result;
}
} // namespace
JsonValue DecodeCompact(std::string_view payload, uint64_t title_id)
{
    const Parsed parsed = Parse(payload, title_id);
    std::vector<std::string> keys;
    for (const Program & p : parsed.programs)
        keys.push_back(Hex(p.sha) + std::string(64 - 2 * ProgramIdentityBytes, '0'));
    return DecodeParsed(parsed, title_id, keys);
}
ProfileInspection Inspect(const std::filesystem::path & path, uint64_t title_id)
{
    const std::uintmax_t size = std::filesystem::file_size(path);
    Check(size <= MaxProfileFileBytes, "Profile size limit");
    std::ifstream file(path, std::ios::binary);
    std::string packed(static_cast<size_t>(size), '\0');
    Check(bool(file.read(packed.data(), static_cast<std::streamsize>(size))) && file.peek() == std::char_traits<char>::eof(),
          "Cannot read profile metadata");
    Check(packed.starts_with(ProfileMagic), "Expected a compressed NXShader profile");
    ProfileInspection result = InspectCompact(Unpack(packed), title_id);
    result.bytes = size;
    return result;
}
} // namespace VideoCommon::ShaderProfile
