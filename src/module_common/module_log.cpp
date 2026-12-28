#include "module_common/module_log.h"
#include "module_common/log.h"
#include <atomic>
#ifdef _WIN32
#include <csignal>
#include <windows.h>
#endif

namespace Common::Log
{

LogLevel g_classLevel[(uint8_t)LogClass::Count];

} // namespace Common::Log

namespace
{

IModuleLogger * g_logger = nullptr;

#ifdef _WIN32
// abort() ends the process without calling the core's exception filter. This also covers std::terminate.
void RaiseAbortException(int)
{
    constexpr DWORD FatalAppExit = 0x40000015; // STATUS_FATAL_APP_EXIT
    RaiseException(FatalAppExit, EXCEPTION_NONCONTINUABLE, 0, nullptr);
}
#endif

} // namespace

void StartModuleLog(IModuleLogger * logger)
{
    g_logger = logger;
    UpdateModuleLogLevels();
#ifdef _WIN32
    // Each module has its own C runtime, and so its own abort().
    std::signal(SIGABRT, RaiseAbortException);
#endif
}

void UpdateModuleLogLevels()
{
    for (uint8_t i = 0; i < (uint8_t)LogClass::Count; i++)
    {
        std::atomic_ref(Common::Log::g_classLevel[i]).store(g_logger->ClassLevel((LogClass)i), std::memory_order_relaxed);
    }
}

void Common::Log::FmtLogMessageImpl(LogClass log_class, LogLevel log_level, const char * filename, unsigned int line_num, const char * function, const char * format, const fmt::format_args & args)
{
    if (g_logger == nullptr)
    {
        return;
    }
    g_logger->Log(log_class, log_level, filename, line_num, function, fmt::vformat(format, args).c_str());
}
