// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <climits>
#include <mutex>
#include <thread>

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h> // For OutputDebugStringW
#endif

#include "yuzu_common/fs/file.h"
#include "yuzu_common/fs/fs.h"
#include "yuzu_common/fs/fs_paths.h"
#include "yuzu_common/fs/path_util.h"
#include "common/literals.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"

#include "yuzu_common/logging/backend.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/logging/log_entry.h"
#include "yuzu_common/logging/text_formatter.h"
#ifdef _WIN32
#include "yuzu_common/crash_dump.h"
#include "yuzu_common/string_util.h"
#endif
#include "common/bounded_threadsafe_queue.h"

namespace Common::Log
{

namespace
{

/**
 * Interface for logging backends.
 */
class Backend
{
public:
    virtual ~Backend() = default;

    virtual void Write(const Entry & entry) = 0;

    virtual void EnableForStacktrace() = 0;

    virtual void Flush() = 0;
};

/**
 * Backend that writes to stderr and with color
 */
class ColorConsoleBackend final : public Backend
{
public:
    explicit ColorConsoleBackend() = default;

    ~ColorConsoleBackend() override = default;

    void Write(const Entry & entry) override
    {
        if (enabled.load(std::memory_order_relaxed))
        {
            PrintColoredMessage(entry);
        }
    }

    void Flush() override
    {
        // stderr shouldn't be buffered
    }

    void EnableForStacktrace() override
    {
        enabled = true;
    }

    void SetEnabled(bool enabled_)
    {
        enabled = enabled_;
    }

private:
    std::atomic_bool enabled{false};
};

/**
 * Backend that writes to a file passed into the constructor
 */
class FileBackend final : public Backend
{
public:
    explicit FileBackend(const std::filesystem::path & filename)
    {
        auto old_filename = filename;
        old_filename += ".old.txt";

        // Existence checks are done within the functions themselves.
        // We don't particularly care if these succeed or not.
        static_cast<void>(FS::RemoveFile(old_filename));
        static_cast<void>(FS::RenameFile(filename, old_filename));

        file = std::make_unique<FS::IOFile>(filename, FS::FileAccessMode::Write,
                                            FS::FileType::TextFile);
    }

    ~FileBackend() override = default;

    void Write(const Entry & entry) override
    {
        if (!enabled)
        {
            return;
        }

        bytes_written += file->WriteString(FormatLogMessage(entry).append(1, '\n'));

        using namespace Common::Literals;
        // Prevent logs from exceeding a set maximum size in the event that log entries are spammed.
        const bool write_limit_exceeded = bytes_written > 100_MiB;
        if (entry.log_level >= LogLevel::Error || write_limit_exceeded)
        {
            if (write_limit_exceeded)
            {
                // Stop writing after the write limit is exceeded.
                // Don't close the file so we can print a stacktrace if necessary
                enabled = false;
            }
            file->Flush();
        }
    }

    void Flush() override
    {
        file->Flush();
    }

    void EnableForStacktrace() override
    {
        enabled = true;
        bytes_written = 0;
    }

private:
    std::unique_ptr<FS::IOFile> file;
    bool enabled = true;
    std::size_t bytes_written = 0;
};

/**
 * Backend that writes to Visual Studio's output window
 */
class DebuggerBackend final : public Backend
{
public:
    explicit DebuggerBackend() = default;

    ~DebuggerBackend() override = default;

    void Write(const Entry & entry) override
    {
#ifdef _WIN32
        // Without a debugger nothing reads it, and formatting and converting every line costs
        if (::IsDebuggerPresent())
        {
            ::OutputDebugStringW(UTF8ToUTF16W(FormatLogMessage(entry).append(1, '\n')).c_str());
        }
#endif
    }

    void Flush() override
    {
    }

    void EnableForStacktrace() override
    {
    }
};

#ifdef ANDROID
/**
 * Backend that writes to the Android logcat
 */
class LogcatBackend : public Backend
{
public:
    explicit LogcatBackend() = default;

    ~LogcatBackend() override = default;

    void Write(const Entry & entry) override
    {
        PrintMessageToLogcat(entry);
    }

    void Flush() override
    {
    }

    void EnableForStacktrace() override
    {
    }
};
#endif

bool initialization_in_progress_suppress_logging = true;

/**
 * Static state as a singleton.
 */
class Impl :
    public IModuleLogger
{
public:
    static Impl & Instance()
    {
        if (!instance)
        {
            throw std::runtime_error("Using Logging instance before its initialization");
        }
        return *instance;
    }

    static void Initialize(IModuleLogger * logger, const char * filterType, const char * logFile = nullptr)
    {
        if (instance)
        {
            LOG_WARNING(Log, "Reinitializing logging backend");
            return;
        }
        Filter filter;
        filter.ParseFilterString(filterType);
        if (logger)
        {
            instance = std::unique_ptr<Impl, decltype(&Deleter)>(new Impl(logger, filter), Deleter);
        }
        else if (logFile != nullptr && logFile[0] != '\0')
        {
            using namespace Common::FS;
            const std::filesystem::path log_path{ToU8String(logFile)};
            if (log_path.has_parent_path())
            {
                void(CreateDirs(log_path.parent_path()));
            }
            instance = std::unique_ptr<Impl, decltype(&Deleter)>(new Impl(log_path, filter), Deleter);
        }
        else
        {
            using namespace Common::FS;
            const auto & log_dir = GetYuzuPath(YuzuPath::LogDir);
            void(CreateDir(log_dir));
            instance = std::unique_ptr<Impl, decltype(&Deleter)>(new Impl(log_dir / LOG_FILE, filter),
                                                                 Deleter);
        }
#ifdef _WIN32
        if (logger == nullptr)
        {
            previous_exception_filter = SetUnhandledExceptionFilter(LogUnhandledException);
        }
#endif
        initialization_in_progress_suppress_logging = false;
    }

    static void Start()
    {
        if (instance)
        {
            std::scoped_lock lock{instance->backend_thread_mutex};
            instance->StartBackendThread();
        }
    }

    static void Stop()
    {
        if (instance)
        {
            std::scoped_lock lock{instance->backend_thread_mutex};
            instance->StopBackendThread();
        }
    }

    static void Flush()
    {
        if (instance)
        {
            instance->FlushBackendThread();
        }
    }

    Impl(const Impl &) = delete;
    Impl & operator=(const Impl &) = delete;

    Impl(Impl &&) = delete;
    Impl & operator=(Impl &&) = delete;

    static void ResetFilter(const char * filterType)
    {
        instance->filter.ParseFilterString(filterType);
    }

    void SetGlobalFilter(const Filter & f)
    {
        filter = f;
    }

    void SetColorConsoleBackendEnabled(bool enabled)
    {
        color_console_backend.SetEnabled(enabled);
    }

    void Log(LogClass log_class, LogLevel log_level, const char * filename, unsigned int line_num, const char * function, const char * message)
    {
        if (modulelogger != nullptr)
        {
            return;
        }
        if (!filter.CheckMessage(log_class, log_level))
        {
            return;
        }
        message_queue.EmplaceWait(CreateEntry(log_class, log_level, filename, line_num, function, std::string(message)));
    }

    void PushEntry(LogClass log_class, LogLevel log_level, const char * filename, unsigned int line_num,
                   const char * function, std::string && message)
    {
        if (modulelogger != nullptr)
        {
            modulelogger->Log(log_class, log_level, filename, line_num, function, message.c_str());
        }
        else
        {
            if (!filter.CheckMessage(log_class, log_level))
            {
                return;
            }
            message_queue.EmplaceWait(CreateEntry(log_class, log_level, filename, line_num, function, std::move(message)));
        }
    }

private:
    Impl(const std::filesystem::path & file_backend_filename, const Filter & filter_) :
        modulelogger(nullptr), filter{filter_}, file_backend{new FileBackend(file_backend_filename)}
    {
    }

    Impl(IModuleLogger * logger, const Filter & filter_) :
        modulelogger{logger}, filter{filter_}, file_backend{nullptr}
    {
    }

    ~Impl() = default;

#ifdef _WIN32
    // Without this, a crash loses every entry below Error still queued or unflushed.
    static LONG WINAPI LogUnhandledException(EXCEPTION_POINTERS * info)
    {
        static std::atomic_flag logged = ATOMIC_FLAG_INIT;
        if (instance && !logged.test_and_set())
        {
            const EXCEPTION_RECORD & record = *info->ExceptionRecord;
            HMODULE module = nullptr;
            wchar_t module_path[MAX_PATH] = {};
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(record.ExceptionAddress), &module))
            {
                GetModuleFileNameW(module, module_path, MAX_PATH);
            }
            const uint64_t offset = reinterpret_cast<uint64_t>(record.ExceptionAddress) - reinterpret_cast<uint64_t>(module);
            instance->WriteCrashEntry(fmt::format("Unhandled exception {:#010x} at {}+{:#x} on thread {}", record.ExceptionCode, UTF16ToUTF8(std::wstring_view{module_path}), offset, GetCurrentThreadId()));
            // After the log, which is then safe if writing the dump fails.
            const wchar_t * dump = Common::WriteCrashDump(info);
            instance->WriteCrashEntry(dump != nullptr ? fmt::format("Crash dump: {}", UTF16ToUTF8(std::wstring_view{dump})) : std::string("No crash dump was written"));
        }
        return previous_exception_filter != nullptr ? previous_exception_filter(info) : EXCEPTION_CONTINUE_SEARCH;
    }

    // The crashing thread may hold the queue or thread lock, or be the logger thread itself, so
    // this never blocks on them; the entry is written directly rather than queued.
    void WriteCrashEntry(std::string && message)
    {
        constexpr DWORD LoggerStopTimeoutMs = 2000;
        const std::unique_lock lock{backend_thread_mutex, std::try_to_lock};
        const bool on_logger_thread = std::this_thread::get_id() == backend_thread.get_id();
        if (lock.owns_lock() && !on_logger_thread && backend_thread.joinable())
        {
            backend_thread.request_stop();
            if (WaitForSingleObject(backend_thread.native_handle(), LoggerStopTimeoutMs) == WAIT_OBJECT_0)
            {
                backend_thread.join();
                Entry entry;
                for (uint32_t count = 0; count < Common::detail::DefaultCapacity && message_queue.TryPop(entry); count++)
                {
                    ForEachBackend([&entry](Backend & backend) { backend.Write(entry); });
                }
            }
        }
        const Entry crash = CreateEntry(LogClass::Log, LogLevel::Critical, TrimSourcePath(__FILE__), __LINE__, __func__, std::move(message));
        ForEachBackend([&crash](Backend & backend) { backend.Write(crash); });
        ForEachBackend([](Backend & backend) { backend.Flush(); });
    }

    static inline LPTOP_LEVEL_EXCEPTION_FILTER previous_exception_filter = nullptr;
#endif

    void StartBackendThread()
    {
        backend_thread = std::jthread([this](std::stop_token stop_token) {
            Common::SetCurrentThreadName("Logger");
            Entry entry;
            const auto write_logs = [this, &entry]() {
                ForEachBackend([&entry](Backend & backend) { backend.Write(entry); });
            };
            while (message_queue.PopWait(entry, stop_token))
            {
                write_logs();
            }

            // Drain remaining entries in the queue
            int max_logs_to_write = filter.IsDebug() ? INT_MAX : 100;
            while (max_logs_to_write-- && message_queue.TryPop(entry))
            {
                write_logs();
            }
        });
    }

    void FlushBackendThread()
    {
        if (std::this_thread::get_id() == backend_thread.get_id())
        {
            ForEachBackend([](Backend & backend) { backend.Flush(); });
            return;
        }
        std::scoped_lock lock{backend_thread_mutex};
        const bool running = backend_thread.joinable();
        StopBackendThread();

        // Other threads keep logging, so stop after a full queue: the caller's messages were in it.
        Entry entry;
        for (uint32_t count = 0; count < Common::detail::DefaultCapacity && message_queue.TryPop(entry); count++)
        {
            ForEachBackend([&entry](Backend & backend) { backend.Write(entry); });
        }
        ForEachBackend([](Backend & backend) { backend.Flush(); });
        if (running)
        {
            StartBackendThread();
        }
    }

    void StopBackendThread()
    {
        backend_thread.request_stop();
        if (backend_thread.joinable())
        {
            backend_thread.join();
        }

        ForEachBackend([](Backend & backend) { backend.Flush(); });
    }

    Entry CreateEntry(LogClass log_class, LogLevel log_level, const char * filename, unsigned int line_nr,
                      const char * function, std::string && message) const
    {
        using std::chrono::duration_cast;
        using std::chrono::microseconds;
        using std::chrono::steady_clock;

        return {
            .timestamp = duration_cast<microseconds>(steady_clock::now() - time_origin),
            .log_class = log_class,
            .log_level = log_level,
            .filename = filename,
            .line_num = line_nr,
            .function = function,
            .message = std::move(message),
        };
    }

    void ForEachBackend(auto lambda)
    {
        lambda(static_cast<Backend &>(debugger_backend));
        lambda(static_cast<Backend &>(color_console_backend));
        if (file_backend != nullptr)
        {
            lambda(static_cast<Backend &>(*file_backend));
        }
#ifdef ANDROID
        lambda(static_cast<Backend &>(lc_backend));
#endif
    }

    static void Deleter(Impl * ptr)
    {
        delete ptr;
    }

    static inline std::unique_ptr<Impl, decltype(&Deleter)> instance{nullptr, Deleter};

    Filter filter;
    IModuleLogger * modulelogger;
    DebuggerBackend debugger_backend{};
    ColorConsoleBackend color_console_backend{};
    std::unique_ptr<FileBackend> file_backend;
#ifdef ANDROID
    LogcatBackend lc_backend{};
#endif

    MPSCQueue<Entry> message_queue{};
    std::chrono::steady_clock::time_point time_origin{std::chrono::steady_clock::now()};
    std::mutex backend_thread_mutex;
    std::jthread backend_thread;
};
} // namespace

void Initialize(IModuleLogger * logger, const char * filterType, const char * logFile)
{
    Impl::Initialize(logger, filterType, logFile);
}

void Start()
{
    Impl::Start();
}

void Stop()
{
    Impl::Stop();
}

void Flush()
{
    Impl::Flush();
}

void ResetFilter(const char * filterType)
{
    Impl::ResetFilter(filterType);
}

void DisableLoggingInTests()
{
    initialization_in_progress_suppress_logging = true;
}

void SetGlobalFilter(const Filter & filter)
{
    Impl::Instance().SetGlobalFilter(filter);
}

void SetColorConsoleBackendEnabled(bool enabled)
{
    Impl::Instance().SetColorConsoleBackendEnabled(enabled);
}

void FmtLogMessageImpl(LogClass log_class, LogLevel log_level, const char * filename, unsigned int line_num, const char * function, const char * format, const fmt::format_args & args)
{
    if (initialization_in_progress_suppress_logging)
    {
        return;
    }
    Impl::Instance().PushEntry(log_class, log_level, filename, line_num, function, fmt::vformat(format, args));
}

IModuleLogger * ModuleLogger()
{
    return &Impl::Instance();
}

} // namespace Common::Log
