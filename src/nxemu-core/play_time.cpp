#include "play_time.h"
#include <cinttypes>
#include <common/json.h>
#include <common/std_string.h>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <system_error>

namespace
{
constexpr std::chrono::minutes kSaveInterval(1);
constexpr uintmax_t kMaxFileBytes = 8 * 1024 * 1024;

int64_t Now()
{
    return static_cast<int64_t>(std::time(nullptr));
}
}

PlayTimeRecords::PlayTimeRecords(std::filesystem::path file) :
    m_file(std::move(file))
{
    Load();
}

PlayTimeRecords::~PlayTimeRecords()
{
    SetPlaying(0);
}

void PlayTimeRecords::SetPlaying(uint64_t programId)
{
    std::lock_guard lock(m_mutex);
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (m_playing != 0)
    {
        const std::chrono::seconds elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - m_since);
        if (elapsed.count() > 0)
        {
            Record & record = m_records[m_playing];
            record.seconds += static_cast<uint64_t>(elapsed.count());
            record.lastPlayed = Now();
            m_since += elapsed;
            m_dirty = true;
        }
    }
    if (programId != m_playing)
    {
        m_playing = programId;
        m_since = now;
        if (programId != 0)
        {
            m_records[programId].lastPlayed = Now();
            m_dirty = true;
        }
        Save();
    }
    else if (now - m_lastSaved >= kSaveInterval)
    {
        Save();
    }
}

PlayTimeRecords::Record PlayTimeRecords::Of(uint64_t programId) const
{
    std::lock_guard lock(m_mutex);
    const RecordMap::const_iterator record = m_records.find(programId);
    return record != m_records.end() ? record->second : Record();
}

void PlayTimeRecords::Clear(uint64_t programId)
{
    std::lock_guard lock(m_mutex);
    if (m_records.erase(programId) != 0)
    {
        if (programId == m_playing)
        {
            m_since = std::chrono::steady_clock::now();
        }
        m_dirty = true;
        Save();
    }
}

void PlayTimeRecords::Load()
{
    std::error_code error;
    const uintmax_t bytes = std::filesystem::file_size(m_file, error);
    if (error || bytes > kMaxFileBytes)
    {
        return;
    }
    std::ifstream input(m_file, std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    JsonValue root;
    if (!JsonReader().Parse(contents.data(), contents.data() + contents.size(), root) || !root.isObject() || !root["games"].isArray())
    {
        return;
    }
    const JsonValue & games = root["games"];
    for (uint32_t i = 0; i < games.size(); i++)
    {
        const JsonValue & item = games[i];
        uint64_t programId = 0;
        if (!item.isObject() || !item["application"].isString() ||
            std::sscanf(item["application"].asString().c_str(), "%16" SCNx64, &programId) != 1 || programId == 0)
        {
            continue;
        }
        Record record;
        record.seconds = item["seconds"].isInt() ? item["seconds"].asUInt64() : 0;
        record.lastPlayed = item["lastPlayed"].isInt() ? item["lastPlayed"].asInt64() : 0;
        m_records[programId] = record;
    }
}

void PlayTimeRecords::Save()
{
    m_lastSaved = std::chrono::steady_clock::now();
    if (!m_dirty)
    {
        return;
    }
    JsonValue games(JsonValueType::Array);
    for (const RecordMap::value_type & entry : m_records)
    {
        const uint64_t programId = entry.first;
        const Record & record = entry.second;
        JsonValue item(JsonValueType::Object);
        item["application"] = std::string(stdstr_f("%016llX", static_cast<unsigned long long>(programId)));
        item["seconds"] = static_cast<int64_t>(record.seconds);
        item["lastPlayed"] = record.lastPlayed;
        games.Append(std::move(item));
    }
    JsonValue root(JsonValueType::Object);
    root["games"] = std::move(games);
    const std::string contents = JsonStyledWriter().write(root);

    std::filesystem::path temporary = m_file;
    temporary += ".tmp";
    std::error_code error;
    std::filesystem::create_directories(m_file.parent_path(), error);
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.flush();
        if (!output)
        {
            output.close();
            std::filesystem::remove(temporary, error);
            return;
        }
    }
    std::filesystem::rename(temporary, m_file, error);
    if (!error)
    {
        m_dirty = false;
    }
}
