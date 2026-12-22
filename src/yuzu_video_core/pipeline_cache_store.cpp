// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/pipeline_cache_store.h"
#include "yuzu_video_core/shader_profile_codec.h"
#include "yuzu_video_core/shader_profile_file_stamp.h"
#include "yuzu_video_core/shader_profile_context.h"
#include "yuzu_video_core/shader_profile_limits.h"
#include "common/sha256.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#ifdef _MSC_VER
#include <share.h>
#endif

namespace VideoCommon::CacheStore
{
namespace
{
constexpr size_t MaxFile = ShaderProfile::MaxLocalCacheBytes;
constexpr size_t MaxFrame = 4 * 1024 * 1024;
constexpr size_t EnvHeader = 68;
constexpr std::string_view Magic = "NXSCACHE";
// Frames may be compressed: this bit is set in their type, the length is the
// stored size and the identity still digests the uncompressed bytes.
// Revision 3 adds blocks: frames that earlier sessions appended, regrouped while
// loading and compressed together.
constexpr u32 Revision = 3;
constexpr unsigned char Packed = 0x80;
constexpr unsigned char BlockType = 4;
constexpr size_t BlockTarget = 4 * 1024 * 1024, MaxBlock = 16 * 1024 * 1024;
constexpr int BlockLevel = 9;
void Check(bool ok)
{
    if (!ok) throw std::runtime_error("Invalid NXEmu local shader cache");
}
void Put(std::string & out, u64 value, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i)
        out.push_back(static_cast<char>(value >> (8 * i)));
}
u64 Get(std::string_view bytes, size_t offset, size_t size)
{
    Check(offset <= bytes.size() && size <= bytes.size() - offset);
    u64 value{};
    for (size_t i = 0; i < size; ++i)
        value |= u64{static_cast<unsigned char>(bytes[offset + i])} << (8 * i);
    return value;
}
std::string Digest(std::string_view bytes)
{
    const std::array<unsigned char, SHA256::DIGEST_SIZE> digest = ShaderProfile::ResourceDigest(bytes);
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
// A same-size rewrite can keep the old write time, which only moves once per
// clock tick. The writers also keep the last bytes they wrote and compare them
// before each append: a replaced or corrupted store differs there, and a full
// parse still only happens when something changed.
constexpr size_t TailBytes = 64 * 1024;
std::string ReadTail(const std::filesystem::path& path, size_t size) {
    const size_t length = std::min(size, TailBytes);
    if (!length) return {};
    std::string tail(length, '\0');
    std::ifstream in(path, std::ios::binary);
    if (!in.seekg(static_cast<std::streamoff>(size - length)) ||
        !in.read(tail.data(), static_cast<std::streamsize>(length))) tail.clear();
    return tail;
}
void KeepTail(std::string& tail, std::string_view written) {
    tail += written;
    if (tail.size() > TailBytes) tail.erase(0, tail.size() - TailBytes);
}
struct ContextIndex { std::set<std::string, std::less<>> ids; size_t valid_bytes{}; std::filesystem::file_time_type modified{}; std::string tail; };

std::FILE* OpenExclusiveStaging(const std::filesystem::path& base, std::filesystem::path& staging_out) {
    static std::atomic<u64> serial{};
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        std::filesystem::path candidate = base;
        if (attempt == 0) {
            candidate += ".tmp";
            std::error_code dir_error;
            if (std::filesystem::is_directory(candidate, dir_error)) {
                throw std::system_error(EISDIR, std::generic_category(),
                                        "Create temporary local shader cache");
            }
        } else {
            candidate += ".tmp." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                         "." + std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
        }
#ifdef _WIN32
        const int fd = _wopen(candidate.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                              _S_IREAD | _S_IWRITE);
#else
        const int fd = ::open(candidate.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
        if (fd < 0) {
            if (errno == EEXIST) continue;
            throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                    "Create temporary local shader cache");
        }
#ifdef _WIN32
        std::FILE* file = _fdopen(fd, "wb");
#else
        std::FILE* file = ::fdopen(fd, "wb");
#endif
        if (!file) {
            const int error = errno;
#ifdef _WIN32
            _close(fd);
#else
            ::close(fd);
#endif
            std::error_code ignored;
            std::filesystem::remove(candidate, ignored);
            throw std::system_error(error ? error : EIO, std::generic_category(),
                                    "Open temporary local shader cache");
        }
        staging_out = std::move(candidate);
        return file;
    }
    throw std::runtime_error("Cannot create unique temporary local shader cache");
}

void DurableCommitFile(std::FILE* file) {
    errno = 0;
    if (std::fflush(file) != 0) {
        throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                "Flush local shader cache");
    }
    int result{};
    do {
#ifdef _WIN32
        result = _commit(_fileno(file));
#else
        result = ::fsync(::fileno(file));
#endif
    } while (result != 0 && errno == EINTR);
    if (result != 0) {
        throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                "Commit local shader cache");
    }
}

void AtomicReplaceFile(const std::filesystem::path& source, const std::filesystem::path& target) {
#ifdef _WIN32
    if (!MoveFileExW(source.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const std::error_code error{static_cast<int>(GetLastError()), std::system_category()};
        throw std::filesystem::filesystem_error("Replace local shader cache", source, target, error);
    }
#else
    std::filesystem::rename(source, target);
#endif
}
// One index per game version and cache file ("vulkan.idx" for vulkan.nxc), in
// that version's folder next to its recording. NXCTX002 names its full context
// so the folder can be identified from it alone.
constexpr size_t ContextHeader = 8 + 64;
// A generated association ("vulkan.generated.idx") lists the records of synthetic recipes: the only way they
// join a version, so losing it can never make them trusted as recorded ones. Builds that do not know it ignore it.
std::filesystem::path ContextPath(const std::filesystem::path& cache, std::string_view context, bool create,
                                  bool generated = false) {
    Check(ShaderProfile::ValidContext(context));
    const std::filesystem::path directory = create ? ShaderProfile::VersionDirectory(cache.parent_path(), context)
                                  : ShaderProfile::FindVersionDirectory(cache.parent_path(), context);
    return directory.empty() ? std::filesystem::path{}
                             : directory / (cache.stem().string() + (generated ? ".generated.idx" : ".idx"));
}
// A torn header or a frame that fails its digest ends the valid prefix; the
// writer truncates there instead of rejecting every later association.
ContextIndex ParseContext(const std::filesystem::path& path, std::string_view context) {
    ContextIndex index;
    if (path.empty() || !std::filesystem::exists(path)) return index;
    const std::uintmax_t size=std::filesystem::file_size(path);
    index.modified=std::filesystem::last_write_time(path);
    Check(size<=ContextHeader+ShaderProfile::MaxVersionPipelines*64ULL);
    std::ifstream in(path,std::ios::binary);
    std::string header(ContextHeader,'\0');
    if(!in.read(header.data(),ContextHeader) || header!="NXCTX002"+std::string(context)) return index;
    index.valid_bytes=ContextHeader;
    std::string frame(64,'\0');
    while(in.read(frame.data(),64)) {
        const std::string id=frame.substr(0,32);
        if(Digest(std::string(context)+id)!=frame.substr(32)) return index;
        index.ids.insert(id); index.valid_bytes+=64;
    }
    Check(in.eof());
    return index;
}
// The files an AppendSession holds open. An index is kept per version: the recipes of a profile can alternate between
// versions, and parsing an index on each switch grows with the import.
bool session_open{};
void OpenHeld(std::ofstream& file, const std::filesystem::path& path) {
#ifdef _MSC_VER
    file.open(path.c_str(), std::ios::binary | std::ios::app, _SH_DENYWR);
#else
    file.open(path, std::ios::binary | std::ios::app);
#endif
    if (!file) throw std::runtime_error("Cannot open the local shader cache for writing; another nxemu may be using it");
}
struct HeldContext { std::ofstream file; ContextIndex index; };
std::map<std::filesystem::path, HeldContext> held_contexts;
void AppendHeldContext(const std::filesystem::path& path, std::string_view context, const std::string& id) {
    const auto [held, fresh]=held_contexts.try_emplace(path);
    try {
        ContextIndex& index=held->second.index;
        if(fresh) {
            index=ParseContext(path,context);
            // Before opening: the open denies writing to this process too.
            if(std::filesystem::exists(path) && index.valid_bytes!=std::filesystem::file_size(path))
                std::filesystem::resize_file(path,index.valid_bytes);
        }
        if(index.ids.contains(id)) return;
        Check(index.ids.size()<ShaderProfile::MaxVersionPipelines);
        if(!held->second.file.is_open()) OpenHeld(held->second.file,path);
        const std::string frame=(index.valid_bytes?std::string{}:"NXCTX002"+std::string(context))+id+Digest(std::string(context)+id);
        held->second.file.write(frame.data(),frame.size());held->second.file.flush();Check(bool(held->second.file));
        index.valid_bytes+=frame.size();
        index.ids.insert(id);
    } catch(...) { held_contexts.erase(held);throw; }
}
void AppendContext(const std::filesystem::path& cache, std::string_view context, const std::string& id,
                   bool generated = false) {
    const std::filesystem::path path=ContextPath(cache,context,true,generated);
    if(session_open) return AppendHeldContext(path,context,id);
    static std::filesystem::path active;
    static ContextIndex index;
    const std::uintmax_t size=std::filesystem::exists(path)?std::filesystem::file_size(path):0;
    const std::filesystem::file_time_type modified=size ? std::filesystem::last_write_time(path) : std::filesystem::file_time_type{};
    if(active!=path || index.valid_bytes!=size || index.modified!=modified || ReadTail(path,size)!=index.tail) {
        index=ParseContext(path,context); active=path;
        if(index.valid_bytes!=size) std::filesystem::resize_file(path,index.valid_bytes);
        index.tail=ReadTail(path,index.valid_bytes);
    }
    if(index.ids.contains(id)) return;
    Check(index.ids.size()<ShaderProfile::MaxVersionPipelines);
    try {
        std::ofstream out(path,std::ios::binary|std::ios::app);
        const std::string frame=(index.valid_bytes?std::string{}:"NXCTX002"+std::string(context))+id+Digest(std::string(context)+id);
        out.write(frame.data(),frame.size());out.flush();out.close();Check(bool(out));
        index.valid_bytes+=frame.size();
        index.ids.insert(id);
        KeepTail(index.tail,frame);
        index.modified=std::filesystem::last_write_time(path);
    } catch(...) { active.clear();index={};throw; }
}
struct Index
{
    size_t valid_bytes{};
    std::map<std::string, std::shared_ptr<const std::string>, std::less<>> code;
    std::map<std::string, SharedShaderBytes, std::less<>> environments;
    std::map<std::string, size_t, std::less<>> code_sizes;
    std::set<std::string, std::less<>> pipelines;
    std::map<std::string, std::string, std::less<>> pipeline_envs;
    std::vector<Record> records;
};
std::string Header(u32 abi)
{
    std::string out(Magic);
    Put(out, Revision, 4);
    Put(out, abi, 4);
    return out;
}
void PutFrameHeader(std::string& out, unsigned char type, size_t length, std::string_view id)
{
    out.push_back(static_cast<char>(type));
    Put(out, length, 4);
    out += id;
}
void PutFrame(std::string& out, unsigned char type, std::string_view id, std::string_view data)
{
    const std::string packed = ShaderProfile::PackFrame(data, type == BlockType ? BlockLevel : 1);
    const std::string_view stored = packed.empty() ? data : std::string_view(packed);
    PutFrameHeader(out, packed.empty() ? type : type | Packed, stored.size(), id);
    out += stored;
}
// Where the blocks are, and the frames appended after them, for Compact.
struct Frame
{
    unsigned char type;
    size_t offset;
};
struct Layout
{
    std::vector<std::pair<size_t, size_t>> blocks; // offset, size
    std::vector<Frame> loose;
    size_t loose_bytes{};
};
// valid_bytes is 0 when the header is missing or torn. A frame that fails its
// digest or references ends the valid prefix, like a torn append: every frame
// before it stays usable and the writer truncates there. Budget limits still throw.
Index Parse(const std::filesystem::path & path, u32 abi, bool records, const ReadLimits& limits = {},
            bool* foreign_header = nullptr, Layout* layout = nullptr)
{
    Index index;
    if (!std::filesystem::exists(path)) return index;
    const std::uintmax_t size = std::filesystem::file_size(path);
    Check(size <= MaxFile);
    std::ifstream file(path, std::ios::binary);
    std::string header(16, '\0');
    if (size < header.size()) return index;
    file.read(header.data(), header.size());
    Check(bool(file));
    if (header != Header(abi))
    {
        if (!foreign_header)
        {
            // A store from another revision or ABI is not damaged, only outdated: say which.
            Check(std::string_view(header).starts_with(Magic));
            throw OutdatedStore("written for storage revision " + std::to_string(Get(header, 8, 4)) +
                                " and shader ABI " + std::to_string(Get(header, 12, 4)) + ", this build uses " +
                                std::to_string(Revision) + " and " + std::to_string(abi));
        }
        *foreign_header = true;
        return index;
    }
    size_t cursor = 16;
    index.valid_bytes = cursor;
    size_t table_bytes{}, record_bytes{};
    // Adds one verified frame; false when it does not fit what precedes it.
    // `collect` keeps only file offsets for Compact, never the loose payloads.
    const auto accept = [&](unsigned char type, std::string_view id, std::string data, bool collect) {
        if (type == 1)
        {
            if (data.empty() || data.size() % 8 != 0 || data.size() > 1024 * 1024) return false;
            if (!index.code.contains(id))
            {
                Check(data.size() <= limits.index_bytes - table_bytes);
                table_bytes += data.size();
                if (collect && layout) layout->loose.push_back({type, cursor});
                index.code_sizes.emplace(std::string(id), data.size());
                index.code.emplace(std::string(id), records ? std::make_shared<const std::string>(std::move(data)) : nullptr);
            }
        }
        else if (type == 2)
        {
            if (data.size() < EnvHeader + 32) return false;
            const std::string_view code_ref{std::string_view(data).substr(EnvHeader, 32)};
            const std::map<std::string, std::shared_ptr<const std::string>, std::less<>>::iterator found = index.code.find(code_ref);
            if (found == index.code.end() || Get(data, 0, 8) != index.code_sizes.at(found->first)) return false;
            if (!index.environments.contains(id))
            {
                const size_t expanded = data.size() - 32;
                Check(expanded <= limits.index_bytes - table_bytes);
                table_bytes += expanded;
                if (collect && layout) layout->loose.push_back({type, cursor});
                SharedShaderBytes env = records ? SharedShaderBytes::FromStore(data,found->second) : SharedShaderBytes{};
                index.environments.emplace(std::string(id), std::move(env));
            }
        }
        else
        {
            if (data.size() < 8) return false;
            const size_t count = static_cast<size_t>(Get(data, 0, 4));
            if (count < 1 || count > 6 || data.size() < 8 + 32 * count) return false;
            const size_t key_size = static_cast<size_t>(Get(data, 4 + 32 * count, 4));
            if (key_size == 0 || key_size > 65536 || data.size() != 8 + 32 * count + key_size) return false;
            for (size_t i = 0; i < count; ++i)
                if (!index.environments.contains(std::string_view(data).substr(4 + 32 * i, 32))) return false;
            const bool fresh = index.pipelines.emplace(id).second;
            if (fresh) index.pipeline_envs.emplace(std::string(id), data.substr(0, 4 + 32 * count));
            if (collect && layout && fresh) layout->loose.push_back({type, cursor});
            if (records && fresh)
            {
                Record record;
                for (size_t i = 0; i < count; ++i)
                {
                    Check(sizeof(SharedShaderBytes) <= limits.record_bytes - record_bytes);
                    record_bytes += sizeof(SharedShaderBytes);
                    const std::map<std::string, SharedShaderBytes, std::less<>>::iterator env_it =
                        index.environments.find(std::string_view(data).substr(4 + 32 * i, 32));
                    record.environments.push_back(env_it->second);
                }
                Check(key_size <= limits.record_bytes - record_bytes);
                record_bytes += key_size;
                record.key = data.substr(8 + 32 * count);
                record.id = id;
                index.records.push_back(std::move(record));
            }
        }
        Check(index.code.size() + index.environments.size() + index.pipelines.size() <= ShaderProfile::MaxLocalCacheObjects);
        return true;
    };
    std::string frame_header(37, '\0'), stored, data;
    while (cursor < size)
    {
        // Read bounded frames rather than retaining an additional full-file copy.
        if (size - cursor < 37) break;
        file.read(frame_header.data(), frame_header.size());
        Check(bool(file));
        const unsigned char stored_type = static_cast<unsigned char>(frame_header[0]);
        const bool packed = (stored_type & Packed) != 0;
        const unsigned char type = static_cast<unsigned char>(stored_type & ~Packed);
        const size_t length = static_cast<size_t>(Get(frame_header, 1, 4));
        const size_t limit = type == BlockType ? MaxBlock : MaxFrame;
        if (length > limit || type < 1 || type > BlockType || length > size - cursor - 37) break;
        const std::string_view id = std::string_view(frame_header).substr(5, 32);
        stored.resize(length);
        file.read(stored.data(), length);
        Check(bool(file));
        data.assign(1, static_cast<char>(type));
        if (packed)
        {
            std::string raw;
            if (!ShaderProfile::UnpackFrame(stored, limit, raw)) break;
            data += raw;
        }
        else
            data += stored;
        if (Digest(data) != id) break;
        data.erase(0, 1);
        if (type == BlockType)
        {
            // A block is checked whole first, then every frame in it must fit: a
            // block is written in one piece, so a mismatch is never a torn append.
            // Frame ids are not digested again: the block digest covers them, and
            // compaction verifies each frame before it goes into a block.
            std::vector<std::pair<size_t, size_t>> frames; // offset, length
            bool whole = true;
            for (size_t at = 0; whole && at < data.size();)
            {
                const unsigned char inner = static_cast<unsigned char>(data[at]);
                const size_t inner_length = data.size() - at >= 37 ? static_cast<size_t>(Get(data, at + 1, 4)) : 0;
                whole = data.size() - at >= 37 && inner >= 1 && inner <= 3 && inner_length <= MaxFrame &&
                        inner_length <= data.size() - at - 37;
                frames.emplace_back(at, inner_length);
                at += 37 + inner_length;
            }
            if (!whole || frames.empty()) break;
            for (const auto & [at, inner_length] : frames)
                Check(accept(static_cast<unsigned char>(data[at]), std::string_view(data).substr(at + 5, 32),
                             data.substr(at + 37, inner_length), false));
            if (layout) layout->blocks.emplace_back(cursor, 37 + length);
        }
        else
        {
            if (!accept(type, id, std::move(data), true)) break;
            if (layout) layout->loose_bytes += 37 + length;
        }
        cursor += 37 + length;
        index.valid_bytes = cursor;
    }
    return index;
}
std::mutex writer_mutex;
struct Writer
{
    Index index;
    size_t disk_size{};
    std::filesystem::file_time_type modified{};
    std::string tail;
    u32 abi{};
    // Weak ownership distinguishes reused addresses without retaining shader
    // bytes after an import. Memoization never trusts a mutable flat buffer.
    std::map<std::weak_ptr<const std::string>,std::string,std::owner_less<>> shared_code_ids;
};
std::filesystem::path writer_path;
Writer writer;
std::ofstream held_store;
std::filesystem::path held_store_path;
void CloseHeldStore() {
    if (held_store_path.empty()) return;
    held_store.close();
    held_store.clear();
    // Without the new write time the next append parses the whole store again.
    std::error_code error;
    const std::filesystem::file_time_type modified = std::filesystem::last_write_time(held_store_path, error);
    if (!error && writer_path == held_store_path && writer.disk_size) writer.modified = modified;
    held_store_path.clear();
}

void SyncWriter(const std::filesystem::path& path,u32 shader_abi) {
    // Nothing else can have written a store this session holds.
    if (held_store_path == path && writer_path == path && writer.abi == shader_abi) return;
    CloseHeldStore();
    if (writer_path != path)
    {
        writer = Writer{};
        writer_path = path;
    }
    const std::uintmax_t size = std::filesystem::exists(path) ? std::filesystem::file_size(path) : 0;
    const std::filesystem::file_time_type modified = size ? std::filesystem::last_write_time(path) : std::filesystem::file_time_type{};
    if (!writer.disk_size || writer.disk_size != size || writer.modified != modified || writer.abi != shader_abi ||
        ReadTail(path, size) != writer.tail)
    {
        bool foreign_header{};
        writer.index = Parse(path, shader_abi, false, {}, &foreign_header);
        writer.shared_code_ids.clear();
        writer.abi = shader_abi;
        if (foreign_header)
        {
            // Another storage or shader ABI: keep it aside once and start a new store,
            // as the legacy cache did, instead of failing every later append.
            std::filesystem::path previous = path;
            previous += ".old";
            AtomicReplaceFile(path, previous);
        }
        else if (writer.index.valid_bytes != size)
            std::filesystem::resize_file(path, writer.index.valid_bytes);
        writer.tail = ReadTail(path, writer.index.valid_bytes);
    }
    writer.disk_size=writer.index.valid_bytes;
    writer.modified=writer.disk_size?std::filesystem::last_write_time(path):std::filesystem::file_time_type{};
}
} // namespace
std::vector<Record> Read(const std::filesystem::path & path, u32 shader_abi, const ReadLimits& limits,
                         std::set<std::string>* record_ids)
{
    Index parsed=Parse(path, shader_abi, true, limits);
    if(record_ids) {
        record_ids->clear();
        for (const std::string& id : parsed.pipelines) record_ids->insert(id);
    }
    return std::move(parsed.records);
}
void Append(const std::filesystem::path & path, u32 shader_abi, const Record & record,
            std::string* record_id, std::string_view context, bool generated)
{
    std::scoped_lock lock(writer_mutex);
    Check(!record.environments.empty() && record.environments.size() <= 6 &&
          !record.key.empty() && record.key.size() <= 65536);
    SyncWriter(path,shader_abi);
    try
    {
        std::string pending;
        if (!writer.index.valid_bytes) pending = Header(shader_abi);
        const auto frame = [&](unsigned char type, const std::string & data, auto & table) {
            Check(data.size() <= MaxFrame);
            const std::string id = Digest(std::string(1, static_cast<char>(type)) + data);
            if (!table.contains(id)) PutFrame(pending, type, id, data);
            return id;
        };
        // Build all frames before touching the file; validate the complete environment layout first.
        std::string pipeline;
        Put(pipeline, record.environments.size(), 4);
        for (const SharedShaderBytes & env : record.environments)
        {
            Check(env.size() >= EnvHeader);
            const size_t code_size = static_cast<size_t>(Get(env.substr(0,8), 0, 8));
            Check(code_size && code_size % 8 == 0 && code_size <= 1024 * 1024 && code_size <= env.size() - EnvHeader);
            const std::shared_ptr<const std::string> program=env.ProgramStorage();
            Check(!program || program->size()==code_size);
            const std::weak_ptr<const std::string> owner(program);
            const std::map<std::weak_ptr<const std::string>, std::string, std::owner_less<>>::iterator known=program ? writer.shared_code_ids.find(owner) : writer.shared_code_ids.end();
            const std::string code_id = known!=writer.shared_code_ids.end() ? known->second :
                frame(1, env.substr(EnvHeader, code_size), writer.index.code);
            if(program && known==writer.shared_code_ids.end()) {
                if(writer.shared_code_ids.size()>=16384)writer.shared_code_ids.clear();
                writer.shared_code_ids.emplace(owner,code_id);
            }
            // Include additions immediately in a temporary index to deduplicate within this record too.
            if (!writer.index.code.contains(code_id))
            {
                writer.index.code.emplace(code_id, nullptr);
                writer.index.code_sizes.emplace(code_id, code_size);
            }
            const std::string metadata = env.substr(0, EnvHeader) + code_id + env.substr(EnvHeader + code_size);
            const std::string env_id = frame(2, metadata, writer.index.environments);
            if (!writer.index.environments.contains(env_id))
            {
                writer.index.environments.emplace(env_id, SharedShaderBytes{});
            }
            pipeline += env_id;
        }
        const size_t env_prefix_size = pipeline.size();
        Put(pipeline, record.key.size(), 4);
        pipeline += record.key;
        const std::string pipeline_id = frame(3, pipeline, writer.index.pipelines);
        if (writer.index.code.size()+writer.index.environments.size()+writer.index.pipelines.size()+1>ShaderProfile::MaxLocalCacheObjects ||
            writer.index.valid_bytes + pending.size() > MaxFile)
            throw std::runtime_error("Local shader cache reached its 1 GiB limit; new entries were not written");
        if (session_open)
        {
            if (held_store_path != path)
            {
                OpenHeld(held_store, path);
                held_store_path = path;
            }
            held_store.write(pending.data(), static_cast<std::streamsize>(pending.size()));
            held_store.flush();
            Check(bool(held_store));
        }
        else
        {
            std::ofstream out(path, std::ios::binary | std::ios::app);
            out.write(pending.data(), static_cast<std::streamsize>(pending.size()));
            out.flush();
            Check(bool(out));
            writer.modified = std::filesystem::last_write_time(path);
        }
        writer.index.pipelines.insert(pipeline_id);
        writer.index.pipeline_envs.try_emplace(pipeline_id, pipeline.substr(0, env_prefix_size));
        writer.index.valid_bytes += pending.size();
        writer.disk_size = writer.index.valid_bytes;
        KeepTail(writer.tail, pending);
        if (!context.empty()) AppendContext(path,context,pipeline_id,generated);
        if(record_id)*record_id=pipeline_id;
    }
    catch (...)
    {
        held_store.close();
        held_store.clear();
        held_store_path.clear();
        writer = Writer{};
        writer_path.clear();
        throw;
    }
}

bool AssociateContext(const std::filesystem::path& path,u32 shader_abi,
                      const std::string& record_id,std::string_view context,bool generated) {
    std::scoped_lock lock(writer_mutex);
    Check(record_id.size()==32 && ShaderProfile::ValidContext(context));
    SyncWriter(path,shader_abi);
    if(!writer.index.pipelines.contains(record_id))return false;
    AppendContext(path,context,record_id,generated);
    return true;
}

bool AliasRecord(const std::filesystem::path& path, u32 shader_abi,
                 const std::string& source_record_id, std::string_view new_key,
                 std::string_view context, bool generated) {
    std::scoped_lock lock(writer_mutex);
    Check(source_record_id.size() == 32 && !new_key.empty() && new_key.size() <= 65536);
    SyncWriter(path, shader_abi);
    const std::map<std::string, std::string, std::less<>>::iterator found = writer.index.pipeline_envs.find(source_record_id);
    if (found == writer.index.pipeline_envs.end()) {
        return false;
    }
    try {
        const std::string& env_prefix = found->second;
        std::string pipeline = env_prefix;
        Put(pipeline, new_key.size(), 4);
        pipeline.append(new_key.data(), new_key.size());
        Check(pipeline.size() <= MaxFrame);
        const std::string pipeline_id = Digest(std::string(1, static_cast<char>(3)) + pipeline);
        if (!writer.index.pipelines.contains(pipeline_id)) {
            std::string pending;
            PutFrame(pending, 3, pipeline_id, pipeline);
            if (writer.index.code.size() + writer.index.environments.size() +
                        writer.index.pipelines.size() + 1 >
                    ShaderProfile::MaxLocalCacheObjects ||
                writer.index.valid_bytes + pending.size() > MaxFile) {
                throw std::runtime_error(
                    "Local shader cache reached its 1 GiB limit; new entries were not written");
            }
            if (session_open) {
                if (held_store_path != path) {
                    OpenHeld(held_store, path);
                    held_store_path = path;
                }
                held_store.write(pending.data(), static_cast<std::streamsize>(pending.size()));
                held_store.flush();
                Check(bool(held_store));
            } else {
                std::ofstream out(path, std::ios::binary | std::ios::app);
                out.write(pending.data(), static_cast<std::streamsize>(pending.size()));
                out.flush();
                Check(bool(out));
                writer.modified = std::filesystem::last_write_time(path);
            }
            writer.index.pipelines.insert(pipeline_id);
            writer.index.pipeline_envs.try_emplace(pipeline_id, env_prefix);
            writer.index.valid_bytes += pending.size();
            writer.disk_size = writer.index.valid_bytes;
            KeepTail(writer.tail, pending);
        }
        if (!context.empty()) {
            AppendContext(path, context, pipeline_id, generated);
        }
        return true;
    } catch (...) {
        held_store.close();
        held_store.clear();
        held_store_path.clear();
        writer = Writer{};
        writer_path.clear();
        throw;
    }
}

bool Compact(const std::filesystem::path& path, u32 shader_abi, size_t min_loose_bytes) {
    return Compact(path, shader_abi, min_loose_bytes, nullptr);
}

bool Compact(const std::filesystem::path& path, u32 shader_abi, size_t min_loose_bytes,
             const CompactHooks* hooks) {
    std::scoped_lock lock(writer_mutex);
    CloseHeldStore();
    if (!std::filesystem::exists(path)) return false;
    // Most loads have nothing to regroup: frame headers alone tell, without
    // decompressing or digesting anything.
    const auto worth = [&] {
        const std::uintmax_t size = std::filesystem::file_size(path);
        std::ifstream in(path, std::ios::binary);
        std::string header(16, '\0');
        if (size < header.size() || !in.read(header.data(), header.size()) || header != Header(shader_abi)) return false;
        size_t loose{};
        std::string frame(37, '\0');
        for (u64 at = header.size(); size - at >= 37 && in.read(frame.data(), frame.size());)
        {
            const u64 length = Get(frame, 1, 4);
            if (length > size - at - 37) break;
            if ((static_cast<unsigned char>(frame[0]) & ~Packed) != BlockType) loose += 37 + length;
            at += 37 + length;
            in.seekg(static_cast<std::streamoff>(at));
        }
        return loose >= min_loose_bytes;
    };
    if (!worth()) return false;
    Layout layout;
    bool foreign{};
    {
        const Index index = Parse(path, shader_abi, false, {}, &foreign, &layout);
        if (foreign || !index.valid_bytes || layout.loose_bytes < min_loose_bytes) return false;
    } // Release the validation index before rewriting the cache.
    // Blocks are copied as they are. The other frames become new blocks, each
    // kind together (code, then environments, then pipelines: every frame still
    // follows what it names), which compresses about twice as well.
    std::filesystem::path staging;
    std::FILE* file{OpenExclusiveStaging(path, staging)};
    size_t total_written{};
    try
    {
        std::ifstream in(path, std::ios::binary);
        const auto write = [&](std::string_view bytes) {
            if (bytes.empty()) return;
            errno = 0;
            if (std::fwrite(bytes.data(), 1, bytes.size(), file) != bytes.size()) {
                throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                        "Write local shader cache");
            }
            total_written += bytes.size();
            if (hooks && hooks->on_write) hooks->on_write(total_written);
        };
        write(Header(shader_abi));
        // Copy existing blocks in bounded chunks instead of retaining the output.
        std::string bytes(64 * 1024, '\0');
        for (const auto & [offset, size] : layout.blocks)
        {
            in.seekg(static_cast<std::streamoff>(offset));
            for (size_t remaining = size; remaining;)
            {
                const size_t count = std::min(remaining, bytes.size());
                in.read(bytes.data(), static_cast<std::streamsize>(count));
                Check(bool(in));
                write(std::string_view(bytes).substr(0, count));
                remaining -= count;
            }
        }
        std::stable_sort(layout.loose.begin(), layout.loose.end(), [](const Frame & a, const Frame & b) { return a.type < b.type; });
        std::string block;
        const auto flush = [&] {
            if (block.empty()) return;
            std::string packed;
            PutFrame(packed, BlockType, Digest(std::string(1, static_cast<char>(BlockType)) + block), block);
            write(packed);
            block.clear();
        };
        std::string header(37, '\0'), stored, data;
        for (const Frame & frame : layout.loose)
        {
            // The first pass verified references and removed duplicates. Reread
            // only the selected frame and verify it again before writing it.
            in.seekg(static_cast<std::streamoff>(frame.offset));
            in.read(header.data(), header.size());
            Check(bool(in));
            const unsigned char type = static_cast<unsigned char>(header[0]);
            const size_t length = static_cast<size_t>(Get(header, 1, 4));
            Check((type & ~Packed) == frame.type && length <= MaxFrame);
            stored.resize(length);
            in.read(stored.data(), static_cast<std::streamsize>(length));
            Check(bool(in));
            if (type & Packed)
                Check(ShaderProfile::UnpackFrame(stored, MaxFrame, data));
            else
                data = stored;
            const std::string_view id = std::string_view(header).substr(5, 32);
            Check(Digest(std::string(1, static_cast<char>(frame.type)) + data) == id);
            PutFrameHeader(block, frame.type, data.size(), id);
            block += data;
            if (block.size() >= BlockTarget) flush();
        }
        flush();
        if (hooks && hooks->on_commit) hooks->on_commit();
        DurableCommitFile(file);
        errno = 0;
        if (std::fclose(std::exchange(file, nullptr)) != 0) {
            throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                    "Close local shader cache");
        }
        in.close();
        // Written exclusively to a unique sibling, durably committed, and replaced atomically:
        // any crash or failed replacement preserves the prior store intact.
        if (hooks && hooks->on_replace) hooks->on_replace(staging, path);
        AtomicReplaceFile(staging, path);
    }
    catch (...)
    {
        if (file) std::fclose(file);
        std::error_code error;
        std::filesystem::remove(staging, error);
        throw;
    }
    writer = Writer{};
    writer_path.clear();
    return true;
}

AppendSession::AppendSession() {
#ifdef _MSC_VER
    std::scoped_lock lock(writer_mutex);
    session_open = true;
#endif
}

AppendSession::~AppendSession() {
    std::scoped_lock lock(writer_mutex);
    session_open = false;
    CloseHeldStore();
    held_contexts.clear();
}

std::filesystem::path ContextIndexPath(const std::filesystem::path& path, std::string_view context) {
    return ContextPath(path,context,false);
}

std::set<std::string> ReadContext(const std::filesystem::path& path, std::string_view context, bool generated) {
    const std::set<std::string, std::less<>> ids{
        ParseContext(ContextPath(path, context, false, generated), context).ids};
    return std::set<std::string>(ids.begin(), ids.end());
}

} // namespace VideoCommon::CacheStore
