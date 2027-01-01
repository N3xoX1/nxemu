#include "save_states.h"
#include <algorithm>
#include <charconv>
#include <common/std_string.h>
#include <ctime>
#include <string>
#include <system_error>
#include <yuzu_common/fs/path_util.h>

namespace
{
constexpr const char * kExtension = ".nxstate";

std::vector<SaveStates::Entry> ListAll(uint64_t programId)
{
    std::vector<SaveStates::Entry> states;
    std::error_code error;
    for (std::filesystem::directory_iterator file(SaveStates::Directory(programId), error), end; !error && file != end; file.increment(error))
    {
        const std::string name = file->path().stem().string();
        int64_t time = 0;
        const std::from_chars_result parsed = std::from_chars(name.data(), name.data() + name.size(), time);
        // Other files, such as a state that the user renamed to keep it, are not ours.
        if (file->path().extension() == kExtension && parsed.ec == std::errc() && parsed.ptr == name.data() + name.size())
        {
            states.push_back({file->path(), time});
        }
    }
    std::ranges::sort(states, std::ranges::greater{}, &SaveStates::Entry::time);
    return states;
}
} // namespace

std::filesystem::path SaveStates::Directory(uint64_t programId)
{
    return Common::FS::GetYuzuPath(Common::FS::YuzuPath::YuzuDir) / "states" / stdstr_f("%016llX", static_cast<unsigned long long>(programId)).c_str();
}

std::filesystem::path SaveStates::NewFile(uint64_t programId)
{
    const std::filesystem::path directory = Directory(programId);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    return directory / (std::to_string(static_cast<int64_t>(std::time(nullptr))) + kExtension);
}

std::vector<SaveStates::Entry> SaveStates::List(uint64_t programId)
{
    std::vector<Entry> states = ListAll(programId);
    if (states.size() > kKept)
    {
        states.erase(states.begin() + kKept, states.end());
    }
    return states;
}

void SaveStates::RemoveOld(uint64_t programId, uint64_t keptBytes)
{
    const std::vector<Entry> states = ListAll(programId);
    uint64_t bytes = 0;
    for (size_t i = 0; i < states.size(); i++)
    {
        std::error_code error;
        const uintmax_t size = std::filesystem::file_size(states[i].path, error);
        bytes += error ? 0 : size;
        if (i >= kKept || (i > 0 && bytes > keptBytes))
        {
            std::filesystem::remove(states[i].path, error);
        }
    }
}
