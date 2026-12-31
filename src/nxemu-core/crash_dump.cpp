// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include "nxemu-core/crash_dump.h"

#ifdef _WIN32
#include <atomic>
#include <cwchar>

#include <windows.h>
// After windows.h, which it needs.
#include <dbghelp.h>
#elif (defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__)
#define NXEMU_CRASH_SIGNALS
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/ucontext.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#else
#include <execinfo.h>
#endif
#endif

namespace Common {
namespace {

constexpr size_t KeptDumps = 5;
constexpr const char* TakenFile = "last_shown.txt";

/// Crash dumps of a directory, oldest first: their names hold the time.
std::vector<std::filesystem::path> ListCrashDumps(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> dumps;
    std::error_code error;
    std::filesystem::directory_iterator entry{directory, error};
    for (; !error && entry != std::filesystem::directory_iterator{}; entry.increment(error)) {
        const std::filesystem::path& path = entry->path();
        if ((path.extension() == ".dmp" || path.extension() == ".txt") && path.filename().native().starts_with(
                                              std::filesystem::path{"nxemu_crash_"}.native())) {
            dumps.push_back(path);
        }
    }
    std::sort(dumps.begin(), dumps.end());
    return dumps;
}

/// Creates the directory and leaves room in it for one more crash dump.
void MakeRoom(const std::filesystem::path& directory) {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    const std::vector<std::filesystem::path> dumps = ListCrashDumps(directory);
    for (size_t i = 0; i + KeptDumps <= dumps.size(); ++i) {
        std::filesystem::remove(dumps[i], error);
    }
}

#ifdef _WIN32
constexpr DWORD WriteTimeoutMs = 30000;
constexpr size_t ExtendedRegistersRoom = 64 * 1024;

using MiniDumpWriteDumpFn = decltype(&MiniDumpWriteDump);

// Plain data: a crash must not depend on the heap, and the thread outlives static destruction.
struct DumpWriter {
    MiniDumpWriteDumpFn write = nullptr;
    HANDLE requested = nullptr;
    HANDLE finished = nullptr;
    wchar_t directory[MAX_PATH] = {};
    wchar_t path[MAX_PATH] = {};
    DWORD thread_id = 0;
    EXCEPTION_POINTERS exception = {};
    CONTEXT registers = {};
    char extended_registers[ExtendedRegistersRoom] = {};
    bool written = false;
    DWORD error = 0;
};
DumpWriter writer;
std::atomic_bool prepared{false};
std::atomic_flag used = ATOMIC_FLAG_INIT;

bool TryWriteDump(HANDLE file, MINIDUMP_TYPE type) {
    MINIDUMP_EXCEPTION_INFORMATION information{writer.thread_id, &writer.exception, FALSE};
    __try {
        if (writer.write(GetCurrentProcess(), GetCurrentProcessId(), file, type, &information,
                         nullptr, nullptr) != FALSE) {
            return true;
        }
        writer.error = GetLastError();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // The threads that wait for the dump have to be told.
        writer.error = GetExceptionCode();
    }
    return false;
}

// Some machines refuse the full dump. The second one has the stacks and the main registers only.
bool TryWriteSimpleDump(HANDLE file) {
    return SetFilePointer(file, 0, nullptr, FILE_BEGIN) == 0 && SetEndOfFile(file) &&
           TryWriteDump(file, MiniDumpNormal);
}

// A thread of its own, started beforehand: the crashing one may have no stack left, or hold the
// lock that starting a thread takes.
DWORD WINAPI WriteRequestedDump(void*) {
    WaitForSingleObject(writer.requested, INFINITE);
    const HANDLE file = CreateFileW(writer.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        // Stacks and what they point to, not the whole memory: that would hold the game's.
        const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(
            MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
            MiniDumpWithIndirectlyReferencedMemory);
        writer.written = TryWriteDump(file, type) || TryWriteSimpleDump(file);
        CloseHandle(file);
        if (!writer.written) {
            DeleteFileW(writer.path);
        }
    } else {
        writer.error = GetLastError();
    }
    SetEvent(writer.finished);
    return 0;
}
#endif

#ifdef NXEMU_CRASH_SIGNALS
constexpr int CrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT};
constexpr int MaxFrames = 64;
constexpr unsigned WriteTimeoutSeconds = 10;

// Plain data, as only async-signal-safe functions may be used once the process crashed.
struct sigaction previous_actions[std::size(CrashSignals)];
char report_directory[PATH_MAX];
char report_version[128];
long utc_offset = 0;
// Also claims the report: a thread that finds it taken always sees who took it.
std::atomic<pthread_t> reporting_thread{};
static_assert(std::atomic<pthread_t>::is_always_lock_free);
std::atomic_int reported_signal{0};
std::atomic_bool report_done{false};
std::atomic_bool prepared{false};
alignas(16) char signal_stack[128 * 1024];

struct CrashContext {
    uintptr_t pc = 0;
    uintptr_t sp = 0;
    uintptr_t fp = 0;
    uintptr_t lr = 0;
};

CrashContext ReadContext(const void* raw_context) {
    const mcontext_t& machine = static_cast<const ucontext_t*>(raw_context)->uc_mcontext;
#if defined(__APPLE__) && defined(__aarch64__)
    return {static_cast<uintptr_t>(machine->__ss.__pc), static_cast<uintptr_t>(machine->__ss.__sp),
            static_cast<uintptr_t>(machine->__ss.__fp), static_cast<uintptr_t>(machine->__ss.__lr)};
#elif defined(__APPLE__) && defined(__x86_64__)
    return {static_cast<uintptr_t>(machine->__ss.__rip),
            static_cast<uintptr_t>(machine->__ss.__rsp),
            static_cast<uintptr_t>(machine->__ss.__rbp), 0};
#elif defined(__aarch64__)
    return {static_cast<uintptr_t>(machine.pc), static_cast<uintptr_t>(machine.sp),
            static_cast<uintptr_t>(machine.regs[29]), static_cast<uintptr_t>(machine.regs[30])};
#elif defined(__x86_64__)
    return {static_cast<uintptr_t>(machine.gregs[REG_RIP]),
            static_cast<uintptr_t>(machine.gregs[REG_RSP]),
            static_cast<uintptr_t>(machine.gregs[REG_RBP]), 0};
#else
    (void)machine;
    return {};
#endif
}

// snprintf is not on the list of async-signal-safe functions, hence this small replacement.
class ReportLine {
public:
    ReportLine& Text(const char* text) {
        while (text != nullptr && *text != '\0' && size < sizeof(data)) {
            data[size++] = *text++;
        }
        return *this;
    }
    ReportLine& Number(uint64_t value, unsigned base = 10, int digits = 1) {
        char reversed[24];
        int count = 0;
        do {
            reversed[count++] = "0123456789abcdef"[value % base];
            value /= base;
        } while (value != 0 || count < digits);
        while (count > 0 && size < sizeof(data)) {
            data[size++] = reversed[--count];
        }
        return *this;
    }
    ReportLine& Hex(uint64_t value) {
        return Text("0x").Number(value, 16);
    }
    // One write per line: what comes before a second crash is kept.
    void Write(int file) {
        if (size == sizeof(data)) {
            --size;
        }
        data[size++] = '\n';
        size_t done = 0;
        while (done < size) {
            const ssize_t count = write(file, data + done, size - done);
            if (count > 0) {
                done += static_cast<size_t>(count);
            } else if (count == 0 || errno != EINTR) {
                break;
            }
        }
        size = 0;
    }
    const char* Terminated() {
        data[size < sizeof(data) ? size : sizeof(data) - 1] = '\0';
        return data;
    }

private:
    char data[PATH_MAX + 512];
    size_t size = 0;
};

/// Module and offset, which find the source line with the symbols of the build.
void AppendAddress(ReportLine& line, uintptr_t address) {
    line.Hex(address);
    Dl_info info{};
    if (address == 0 || dladdr(reinterpret_cast<void*>(address), &info) == 0 ||
        info.dli_fname == nullptr) {
        return;
    }
    const char* name = std::strrchr(info.dli_fname, '/');
    line.Text(" ").Text(name != nullptr ? name + 1 : info.dli_fname);
    line.Text("+").Hex(address - reinterpret_cast<uintptr_t>(info.dli_fbase));
    if (info.dli_sname != nullptr) {
        line.Text(" (").Text(info.dli_sname);
        line.Text("+").Hex(address - reinterpret_cast<uintptr_t>(info.dli_saddr)).Text(")");
    }
}

int CollectFrames(const CrashContext& context, uintptr_t (&frames)[MaxFrames]) {
    int count = 0;
    frames[count++] = context.pc;
#ifdef __APPLE__
    // backtrace() stops at the signal stack. Every function keeps a frame pointer here, and the
    // kernel does the reads, so that a damaged stack ends the list instead of crashing again.
    constexpr uintptr_t AddressMask = (uintptr_t{1} << 47) - 1; // Without the pointer signature.
    uintptr_t frame = context.fp;
    while (count < MaxFrames && frame != 0 && frame % sizeof(uintptr_t) == 0) {
        uintptr_t record[2] = {};
        mach_vm_size_t size = 0;
        if (mach_vm_read_overwrite(mach_task_self(), frame, sizeof(record),
                                   reinterpret_cast<mach_vm_address_t>(record),
                                   &size) != KERN_SUCCESS ||
            (record[1] & AddressMask) == 0) {
            break;
        }
        frames[count++] = record[1] & AddressMask;
        if (record[0] <= frame) {
            break;
        }
        frame = record[0];
    }
#else
    void* addresses[MaxFrames];
    const int total = backtrace(addresses, MaxFrames);
    // The first ones are this file's and the signal trampoline.
    int first = 0;
    while (first < total && reinterpret_cast<uintptr_t>(addresses[first]) != context.pc) {
        ++first;
    }
    for (int i = first == total ? 0 : first + 1; i < total && count < MaxFrames; ++i) {
        frames[count++] = reinterpret_cast<uintptr_t>(addresses[i]);
    }
#endif
    return count;
}

#ifndef __APPLE__
/// Where the code of each module is. With it, the addresses are enough to find the source lines.
void WriteModules(int file) {
    const int maps = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (maps < 0) {
        return;
    }
    static ReportLine line;
    static char data[4096];
    static char entry[PATH_MAX + 128];
    size_t size = 0;
    while (true) {
        const ssize_t count = read(maps, data, sizeof(data));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            break;
        }
        for (ssize_t i = 0; i < count; ++i) {
            if (data[i] != '\n') {
                if (size < sizeof(entry) - 1) {
                    entry[size++] = data[i];
                }
                continue;
            }
            entry[size] = '\0';
            size = 0;
            // Generated code has no file, and there can be a lot of it.
            if (std::strstr(entry, " r-xp ") != nullptr && std::strchr(entry, '/') != nullptr) {
                line.Text(entry).Write(file);
            }
        }
    }
    close(maps);
}
#endif

const char* SignalName(int signal) {
    switch (signal) {
    case SIGSEGV:
        return "SIGSEGV";
    case SIGBUS:
        return "SIGBUS";
    case SIGILL:
        return "SIGILL";
    case SIGFPE:
        return "SIGFPE";
    case SIGTRAP:
        return "SIGTRAP";
    case SIGABRT:
        return "SIGABRT";
    default:
        return "unknown";
    }
}

void WriteReport(int signal, const siginfo_t* info, const void* raw_context) {
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    // localtime may take locks.
    const std::chrono::sys_seconds time{std::chrono::seconds{now.tv_sec + utc_offset}};
    const std::chrono::sys_days day = std::chrono::floor<std::chrono::days>(time);
    const std::chrono::year_month_day date{day};
    const std::chrono::hh_mm_ss clock{time - day};

    static ReportLine line;
    static ReportLine path;
    path.Text(report_directory).Text("/nxemu_crash_");
    path.Number(static_cast<uint64_t>(static_cast<int>(date.year())), 10, 4);
    path.Number(static_cast<unsigned>(date.month()), 10, 2);
    path.Number(static_cast<unsigned>(date.day()), 10, 2).Text("-");
    path.Number(static_cast<uint64_t>(clock.hours().count()), 10, 2);
    path.Number(static_cast<uint64_t>(clock.minutes().count()), 10, 2);
    path.Number(static_cast<uint64_t>(clock.seconds().count()), 10, 2).Text(".txt");
    const int file = open(path.Terminated(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (file < 0) {
        return;
    }
    const CrashContext context = ReadContext(raw_context);
    line.Text("NXEmu ").Text(report_version).Write(file);
    line.Text("Signal ").Text(SignalName(signal)).Text(" (").Number(static_cast<uint64_t>(signal));
    line.Text("), code ").Number(static_cast<uint32_t>(info->si_code)).Write(file);
    if (signal != SIGABRT) {
        line.Text("Fault address ").Hex(reinterpret_cast<uintptr_t>(info->si_addr)).Write(file);
    }
    line.Text("pc ").Hex(context.pc).Text(" sp ").Hex(context.sp).Text(" fp ").Hex(context.fp);
    line.Text(" lr ").Hex(context.lr).Write(file);
#ifndef __APPLE__
    line.Text("Code of the modules:").Write(file);
    WriteModules(file);
#endif

    // From here on, the unwinder and the dynamic linker may wait for a lock that a stopped thread
    // holds. OnReportTimeout ends the process then, and the lines above are already written.
    line.Text("Crashed at ");
    AppendAddress(line, context.pc);
    line.Write(file);

    if (context.lr != 0) {
        // The caller, when the function that crashed calls none and so has no frame of its own.
        line.Text("Link register ");
        AppendAddress(line, context.lr);
        line.Write(file);
    }

    line.Text("Call stack:").Write(file);
    static uintptr_t frames[MaxFrames];
    const int count = CollectFrames(context, frames);
    for (int i = 0; i < count; ++i) {
        line.Text("#").Number(static_cast<uint64_t>(i)).Text(" ");
        AppendAddress(line, frames[i]);
        line.Write(file);
    }
    close(file);
    line.Text("NXEmu crashed, report: ").Text(path.Terminated()).Write(STDERR_FILENO);
}

/// Ends the process with the signal of the crash, so that the system still makes its own report.
void OnReportTimeout(int) {
    const int signal = reported_signal.load();
    struct sigaction fallback {};
    fallback.sa_handler = SIG_DFL;
    sigaction(signal, &fallback, nullptr);
    // Blocked when this interrupts the crash handler.
    sigset_t crash_signal;
    sigemptyset(&crash_signal);
    sigaddset(&crash_signal, signal);
    pthread_sigmask(SIG_UNBLOCK, &crash_signal, nullptr);
    raise(signal);
}

void OnCrashSignal(int signal, siginfo_t* info, void* raw_context) {
    const int saved_errno = errno;
    pthread_t reporter{};
    if (reporting_thread.compare_exchange_strong(reporter, pthread_self())) {
        reported_signal.store(signal);
        // Another thread may have crashed with the lock of the dynamic linker: end the process
        // then, rather than leave it hanging.
        struct sigaction expire {};
        expire.sa_handler = OnReportTimeout;
        expire.sa_flags = SA_ONSTACK;
        sigemptyset(&expire.sa_mask);
        sigaction(SIGALRM, &expire, nullptr);
        sigset_t alarm_signal;
        sigemptyset(&alarm_signal);
        sigaddset(&alarm_signal, SIGALRM);
        pthread_sigmask(SIG_UNBLOCK, &alarm_signal, nullptr);
        alarm(WriteTimeoutSeconds);
        WriteReport(signal, info, raw_context);
        alarm(0);
        report_done.store(true);
    } else if (!pthread_equal(reporter, pthread_self())) {
        // Ending the process here would cut the report short.
        while (!report_done.load()) {
            usleep(10000);
        }
    }

    for (size_t i = 0; i < std::size(CrashSignals); ++i) {
        if (CrashSignals[i] == signal) {
            sigaction(signal, &previous_actions[i], nullptr);
        }
    }
    // Returning repeats a faulting instruction, so the system's own report shows the real cause.
    // A signal that was sent, or that follows a breakpoint, has to be sent again.
    // macOS gives a sent SIGSEGV the code of a fault: there, the next one ends the process.
    const bool sent = info->si_code <= 0;
    if (sent || signal == SIGTRAP || signal == SIGABRT) {
        raise(signal);
    }
    errno = saved_errno;
}
#endif

} // Anonymous namespace

std::filesystem::path TakeNewCrashDump(const std::filesystem::path& directory) {
    const std::vector<std::filesystem::path> dumps = ListCrashDumps(directory);
    if (dumps.empty()) {
        return {};
    }
    // The names are plain ASCII.
    const std::string newest = dumps.back().filename().string();
    std::string taken;
    std::ifstream{directory / TakenFile} >> taken;
    if (newest <= taken) {
        return {};
    }
    std::ofstream{directory / TakenFile, std::ios::trunc} << newest << '\n';
    return dumps.back();
}

#ifdef _WIN32
void PrepareCrashDumps(const std::filesystem::path& directory, const char*) {
    // Leaves room for the name of the file.
    if (prepared.load() || directory.native().size() + 40 > MAX_PATH) {
        return;
    }
    MakeRoom(directory);

    const HMODULE library =
        LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (library == nullptr) {
        return;
    }
    writer.write =
        reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(library, "MiniDumpWriteDump"));
    writer.requested = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    writer.finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (writer.write == nullptr || writer.requested == nullptr || writer.finished == nullptr) {
        return;
    }
    wcscpy_s(writer.directory, directory.c_str());
    const HANDLE thread = CreateThread(nullptr, 0, WriteRequestedDump, nullptr, 0, nullptr);
    if (thread == nullptr) {
        return;
    }
    CloseHandle(thread);
    // For a stack overflow of this thread: by default only about 10 KB are left to handle it, not
    // always enough for the crash to be reported. The others keep the stack that they have.
    ULONG reserved_stack = 32 * 1024;
    SetThreadStackGuarantee(&reserved_stack);
    prepared.store(true);
}

const wchar_t* WriteCrashDump(_EXCEPTION_POINTERS* exception) {
    if (!prepared.load()) {
        return nullptr;
    }
    if (!used.test_and_set()) {
        SYSTEMTIME now;
        GetLocalTime(&now);
        swprintf_s(writer.path, L"%ls\\nxemu_crash_%04u%02u%02u-%02u%02u%02u.dmp",
                   writer.directory, now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
                   now.wSecond);
        writer.thread_id = GetCurrentThreadId();
        // Windows 10 always reads the extended registers behind these, even past the end of the stack,
        // and then writes no dump. The copy has room behind it, but does not hold them.
        writer.registers = *exception->ContextRecord;
        writer.registers.ContextFlags &= ~(CONTEXT_XSTATE & ~CONTEXT_AMD64);
        writer.exception = {exception->ExceptionRecord, &writer.registers};
        SetEvent(writer.requested);
    }
    const bool finished = WaitForSingleObject(writer.finished, WriteTimeoutMs) == WAIT_OBJECT_0;
    return finished && writer.written ? writer.path : nullptr;
}

unsigned long CrashDumpError() {
    return writer.error;
}
#elif defined(NXEMU_CRASH_SIGNALS)
void PrepareCrashDumps(const std::filesystem::path& directory, const char* version) {
    std::error_code error;
    const std::string absolute = std::filesystem::absolute(directory, error).string();
    if (error || prepared.exchange(true) || absolute.size() >= sizeof(report_directory)) {
        return;
    }
    MakeRoom(directory);
    std::memcpy(report_directory, absolute.c_str(), absolute.size() + 1);
    std::snprintf(report_version, sizeof(report_version), "%s", version);
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (localtime_r(&now, &local) != nullptr) {
        utc_offset = local.tm_gmtoff;
    }
#ifndef __APPLE__
    // The first call loads the unwinder, which allocates memory.
    void* frame = nullptr;
    (void)backtrace(&frame, 1);
#endif
    // For a stack overflow of this thread. The others keep the stack that they have.
    stack_t stack{};
    if (sigaltstack(nullptr, &stack) == 0 && (stack.ss_flags & SS_DISABLE) != 0) {
        stack = {};
        stack.ss_sp = signal_stack;
        stack.ss_size = sizeof(signal_stack);
        sigaltstack(&stack, nullptr);
    }
    struct sigaction action {};
    action.sa_sigaction = OnCrashSignal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < std::size(CrashSignals); ++i) {
        sigaction(CrashSignals[i], &action, &previous_actions[i]);
    }
}
#else
void PrepareCrashDumps(const std::filesystem::path&, const char*) {}
#endif

} // namespace Common
