// Crashes a child process and checks what its log and its crash dump keep of it.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <windows.h>
// After windows.h, which it needs.
#include <dbghelp.h>

#include "yuzu_common/crash_dump.h"
#include "yuzu_common/logging/backend.h"
#include "yuzu_common/logging/log.h"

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

static int RunChild(const char* log_file) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    Common::Log::Initialize(nullptr, "*:Info", log_file);
    Common::Log::Start();
    Common::PrepareCrashDumps(std::filesystem::path(log_file).parent_path(), "test");
    LOG_INFO(Frontend, "last step");
    // A system function that faults on an address that is easy to recognise.
    using CopyMemoryFn = void*(__cdecl*)(void*, const void*, size_t);
    const auto copy = reinterpret_cast<CopyMemoryFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "memcpy"));
    char target[16];
    copy(target, reinterpret_cast<const void*>(0x1230), sizeof(target));
    return target[0];
}

int main(int argc, char** argv) {
    if (argc == 2) {
        return RunChild(argv[1]);
    }
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / "nxemu_test_crash_dump";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const std::filesystem::path log = directory / "log.txt";
    // The oldest ones have to go, a file of another name has to stay.
    for (const char* name : {"nxemu_crash_20200101-000001.dmp", "nxemu_crash_20200101-000002.dmp",
                             "nxemu_crash_20200101-000003.dmp", "nxemu_crash_20200101-000004.dmp",
                             "nxemu_crash_20200101-000005.dmp", "nxemu_crash_20200101-000006.dmp",
                             "another.dmp"}) {
        std::ofstream(directory / name) << name;
    }
    std::string command = "\"" + std::string(argv[0]) + "\" \"" + log.string() + "\"";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &startup, &process)) {
        std::printf("CreateProcess failed: %lu\n", GetLastError());
        return 1;
    }
    WaitForSingleObject(process.hProcess, 60000);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    std::ifstream input(log);
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    std::printf("exit code %#lx\n%s\n", code, text.c_str());
    int failures = 0;
    for (const char* expected :
         {"last step", "Unhandled exception 0xc0000005", "Crash dump: "}) {
        if (text.find(expected) == std::string::npos) {
            std::printf("missing: %s\n", expected);
            ++failures;
        }
    }
    const std::filesystem::path dump = Common::TakeNewCrashDump(directory);
    std::error_code error;
    std::printf("dump %s, %llu bytes\n", dump.string().c_str(),
                static_cast<unsigned long long>(std::filesystem::file_size(dump, error)));
    if (DumpedException(dump) != 0xC0000005) {
        std::puts("the dump does not hold the exception");
        ++failures;
    }
    if (std::filesystem::exists(directory / "nxemu_crash_20200101-000002.dmp") ||
        !std::filesystem::exists(directory / "nxemu_crash_20200101-000003.dmp") ||
        !std::filesystem::exists(directory / "another.dmp")) {
        std::puts("wrong dumps removed");
        ++failures;
    }
    if (dump.empty() || !Common::TakeNewCrashDump(directory).empty()) {
        std::puts("the dump has to be reported once");
        ++failures;
    }
    std::puts(failures == 0 && code == 0xC0000005 ? "PASS" : "FAIL");
    return failures != 0 || code != 0xC0000005;
}
