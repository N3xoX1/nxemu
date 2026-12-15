#include "recompiler_log.h"

#include <fmt/format.h>
#include <yuzu_common/fs/path_util.h>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace
{
constexpr uint64_t kMaxFileBytes = 300ull * 1024 * 1024;

std::mutex g_lock;
std::FILE * g_file = nullptr;
std::atomic<bool> g_stopped = false;
uint64_t g_bytes = 0;

bool Open()
{
    if (g_file != nullptr)
    {
        return true;
    }
    const std::filesystem::path dir = Common::FS::GetYuzuPath(Common::FS::YuzuPath::LogDir);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path = dir / "recompiler.log";
#ifdef _WIN32
    g_file = _wfopen(path.c_str(), L"wb");
#else
    g_file = std::fopen(path.c_str(), "wb");
#endif
    g_stopped = g_file == nullptr;
    return g_file != nullptr;
}
} // namespace

namespace RecompilerLog
{
bool CanRecord()
{
    return !g_stopped;
}

void Write(uint32_t coreIndex, bool application, uint64_t startPc, const std::string & blockLog)
{
    std::string entry = fmt::format("====== Block {:016X} ======\nCore: {}   Process: {}\n", startPc, coreIndex, application ? "application" : "system");
    entry += blockLog;
    entry += '\n';

    std::lock_guard lock(g_lock);
    if (g_stopped || !Open())
    {
        return;
    }
    if (g_bytes + entry.size() > kMaxFileBytes)
    {
        static constexpr char note[] = "====== The log reached its size limit; later blocks are not recorded ======\n";
        std::fwrite(note, 1, sizeof(note) - 1, g_file);
        std::fflush(g_file);
        g_stopped = true;
        return;
    }
    std::fwrite(entry.data(), 1, entry.size(), g_file);
    // Flushed per entry so the log still holds the last blocks compiled when the emulator crashes.
    std::fflush(g_file);
    g_bytes += entry.size();
}

void Close()
{
    std::lock_guard lock(g_lock);
    if (g_file != nullptr)
    {
        std::fclose(g_file);
        g_file = nullptr;
    }
    g_bytes = 0;
    g_stopped = false;
}
} // namespace RecompilerLog
