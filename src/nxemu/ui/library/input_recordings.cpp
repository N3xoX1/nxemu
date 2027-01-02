#include "input_recordings.h"
#include <algorithm>
#include <charconv>
#include <common/std_string.h>
#include <ctime>
#include <functional>
#include <nxemu/ui/library/play_time.h>
#include <system_error>
#include <utility>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>

namespace
{
constexpr const char * kExtension = ".nxmovie";

std::string Name(const std::filesystem::path & path)
{
    std::string name = Common::FS::PathToUTF8String(path.stem());
    int64_t time = 0;
    const std::from_chars_result parsed = std::from_chars(name.data(), name.data() + name.size(), time);
    if (parsed.ec == std::errc() && parsed.ptr == name.data() + name.size())
    {
        if (std::string date = PlayTime::Date(time); !date.empty())
        {
            return date;
        }
    }
    return name;
}
} // namespace

std::filesystem::path InputRecordings::Directory(uint64_t programId)
{
    return Common::FS::GetYuzuPath(Common::FS::YuzuPath::YuzuDir) / "inputs" / stdstr_f("%016llX", static_cast<unsigned long long>(programId)).c_str();
}

std::filesystem::path InputRecordings::NewFile(uint64_t programId)
{
    const std::filesystem::path directory = Directory(programId);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    return directory / (std::to_string(static_cast<int64_t>(std::time(nullptr))) + kExtension);
}

std::filesystem::path InputRecordings::StateFile(const std::filesystem::path & recording)
{
    std::filesystem::path state = recording;
    return state.replace_extension(".nxstate");
}

std::vector<InputRecordings::Entry> InputRecordings::List(uint64_t programId)
{
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    std::error_code error;
    for (std::filesystem::directory_iterator file(Directory(programId), error), end; !error && file != end; file.increment(error))
    {
        std::error_code timeError;
        const std::filesystem::file_time_type time = file->last_write_time(timeError);
        if (!timeError && file->path().extension() == kExtension)
        {
            files.emplace_back(time, file->path());
        }
    }
    std::sort(files.begin(), files.end(), std::greater<>());

    std::vector<Entry> recordings;
    for (size_t i = 0; i < files.size() && i < kListed; i++)
    {
        recordings.push_back({files[i].second, Name(files[i].second), std::filesystem::exists(StateFile(files[i].second), error)});
    }
    return recordings;
}
