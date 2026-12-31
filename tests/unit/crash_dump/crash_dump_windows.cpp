// Crashes child processes and checks what the log and the crash dump of each one keep of it.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
// After windows.h, which it needs.
#include <dbghelp.h>

#include "module_common/log.h"
#include "nxemu-core/crash_dump.h"
#include "nxemu-core/logging/backend.h"

// A heap that a crash left damaged: this thread cannot allocate any more, or not for a while.
static thread_local bool damaged_heap = false;
static thread_local bool slow_heap = false;

void* operator new(size_t size) {
    if (damaged_heap) {
        RaiseException(0xC0000374, 0, 0, nullptr); // STATUS_HEAP_CORRUPTION
    }
    if (slow_heap) {
        slow_heap = false;
        Sleep(1000);
    }
    if (void* const memory = std::malloc(size != 0 ? size : 1)) {
        return memory;
    }
    throw std::bad_alloc();
}
void operator delete(void* memory) noexcept {
    std::free(memory);
}
void operator delete(void* memory, size_t) noexcept {
    std::free(memory);
}

// The exception that a dump was written for, 0 when it cannot be read.
static DWORD DumpedException(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    const std::string data{std::istreambuf_iterator<char>(input), {}};
    const auto read = [&data](size_t offset, auto& value) {
        if (offset > data.size() || data.size() - offset < sizeof(value)) {
            return false;
        }
        std::memcpy(&value, data.data() + offset, sizeof(value));
        return true;
    };
    MINIDUMP_HEADER header{};
    if (!read(0, header) || header.Signature != MINIDUMP_SIGNATURE) {
        return 0;
    }
    for (ULONG32 i = 0; i < header.NumberOfStreams; ++i) {
        MINIDUMP_DIRECTORY stream{};
        MINIDUMP_EXCEPTION_STREAM exception{};
        if (read(header.StreamDirectoryRva + i * sizeof(stream), stream) &&
            stream.StreamType == ExceptionStream && read(stream.Location.Rva, exception)) {
            return exception.ExceptionRecord.ExceptionCode;
        }
    }
    return 0;
}

static int ReadBadAddress() {
    // A system function that faults on an address that is easy to recognise.
    using CopyMemoryFn = void*(__cdecl*)(void*, const void*, size_t);
    const CopyMemoryFn copy = reinterpret_cast<CopyMemoryFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "memcpy"));
    char target[16];
    copy(target, reinterpret_cast<const void*>(0x1230), sizeof(target));
    return target[0];
}

#pragma warning(suppress : 4717) // Recursive on all paths: on purpose.
__declspec(noinline) static int Overflow(int depth) {
    volatile char block[1024];
    block[0] = static_cast<char>(depth);
    return Overflow(depth + 1) + block[0];
}

static LONG DumpWithRegistersAtEndOfMemory(const EXCEPTION_POINTERS* exception) {
    constexpr size_t PageSize = 4096;
    char* const pages =
        static_cast<char*>(VirtualAlloc(nullptr, 2 * PageSize, MEM_RESERVE, PAGE_NOACCESS));
    VirtualAlloc(pages, PageSize, MEM_COMMIT, PAGE_READWRITE);
    CONTEXT* const registers = reinterpret_cast<CONTEXT*>(pages + PageSize - sizeof(CONTEXT));
    *registers = *exception->ContextRecord;
    EXCEPTION_POINTERS copy{exception->ExceptionRecord, registers};
    Common::WriteCrashDump(&copy);
    return EXCEPTION_EXECUTE_HANDLER;
}

static int RaiseWithRegistersAtEndOfMemory() {
    __try {
        RaiseException(0xE0000002, 0, 0, nullptr);
    } __except (DumpWithRegistersAtEndOfMemory(GetExceptionInformation())) {
    }
    return 1;
}

static int RunChild(const std::string& mode, const std::filesystem::path& directory) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    Common::Log::Initialize("*:Info", (directory / "log.txt").string().c_str());
    Common::Log::Start();
    Common::PrepareCrashDumps(directory, "test");
    LOG_INFO(Frontend, "last step");
    if (mode == "access") {
        return ReadBadAddress();
    }
    if (mode == "overflow") {
        return Overflow(0);
    }
    if (mode == "abort") {
        std::abort();
    }
    if (mode == "heap") {
        damaged_heap = true;
        return ReadBadAddress();
    }
    if (mode == "threads") {
        // The second crash comes while the first one is being logged.
        std::thread first([] {
            slow_heap = true;
            ReadBadAddress();
        });
        Sleep(300);
        RaiseException(0xE0000001, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    }
    if (mode == "registers") {
        return RaiseWithRegistersAtEndOfMemory();
    }
    if (mode == "exception") {
        throw std::runtime_error("not caught");
    }
    return 0;
}

struct Case {
    std::string mode;
    DWORD exception;
    DWORD exit_code; // 0 when it depends on which thread ends the process.
    std::vector<std::string> expected;
};

static int Check(const char* program, const Case& test, const std::filesystem::path& root) {
    const std::filesystem::path directory = root / test.mode;
    std::filesystem::create_directories(directory);
    // The oldest ones have to go, a file of another name has to stay.
    for (int i = 1; i <= 6; ++i) {
        std::ofstream(directory / ("nxemu_crash_20200101-00000" + std::to_string(i) + ".dmp"));
    }
    std::ofstream(directory / "another.dmp");
    std::string command =
        "\"" + std::string(program) + "\" " + test.mode + " \"" + directory.string() + "\"";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &startup, &process)) {
        std::printf("CreateProcess failed: %lu\n", GetLastError());
        return 1;
    }
    DWORD code = 0;
    if (WaitForSingleObject(process.hProcess, 60000) != WAIT_OBJECT_0) {
        TerminateProcess(process.hProcess, 0);
        WaitForSingleObject(process.hProcess, INFINITE);
    }
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    int failures = 0;
    const auto fail = [&](const std::string& reason) {
        std::printf("%s: %s\n", test.mode.c_str(), reason.c_str());
        ++failures;
    };
    std::ifstream input(directory / "log.txt");
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    std::printf("--- %s: exit code %#lx\n%s\n", test.mode.c_str(), code, text.c_str());
    if (test.exit_code != 0 ? code != test.exit_code : code == 0) {
        fail("wrong exit code");
    }
    for (const std::string& expected : test.expected) {
        if (text.find(expected) == std::string::npos) {
            fail("missing: " + expected);
        }
    }
    const std::filesystem::path dump = Common::TakeNewCrashDump(directory);
    if (DumpedException(dump) != test.exception) {
        fail("the dump does not hold the exception");
    }
    if (std::filesystem::exists(directory / "nxemu_crash_20200101-000002.dmp") ||
        !std::filesystem::exists(directory / "nxemu_crash_20200101-000003.dmp") ||
        !std::filesystem::exists(directory / "another.dmp")) {
        fail("wrong dumps removed");
    }
    if (dump.empty() || !Common::TakeNewCrashDump(directory).empty()) {
        fail("the dump has to be reported once");
    }
    return failures;
}

int main(int argc, char** argv) {
    if (argc == 3) {
        return RunChild(argv[1], argv[2]);
    }
    const std::vector<Case> cases{
        {"access", 0xC0000005, 0xC0000005, {"last step", "Unhandled exception 0xc0000005", "Crash dump: "}},
        {"overflow", 0xC00000FD, 0xC00000FD, {"last step", "Unhandled exception 0xc00000fd", "Crash dump: "}},
        // The exception that the handler of abort() raises.
        {"abort", 0x40000015, 0x40000015, {"last step", "Unhandled exception 0x40000015", "Crash dump: "}},
        // Logging it fails, the dump still holds the first exception.
        {"heap", 0xC0000005, 0xC0000005, {}},
        {"threads", 0xC0000005, 0, {"last step", "Unhandled exception 0xc0000005", "Crash dump: "}},
        // As for a crash with hardly any stack in use, on a processor with many registers.
        {"registers", 0xE0000002, 1, {}},
        // Not caught: std::terminate then calls abort().
        {"exception", 0xE06D7363, 0x40000015, {"last step", "Unhandled exception 0xe06d7363", "Crash dump: "}},
    };
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "nxemu_test_crash_dump";
    std::filesystem::remove_all(root);
    int failures = 0;
    for (const Case& test : cases) {
        failures += Check(argv[0], test, root);
    }
    std::puts(failures == 0 ? "PASS" : "FAIL");
    return failures != 0;
}
