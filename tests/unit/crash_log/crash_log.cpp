// Crashes a child process and checks what the log keeps of it.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <windows.h>

#include "yuzu_common/logging/backend.h"
#include "yuzu_common/logging/log.h"

static int RunChild(const char* log_file) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    Common::Log::Initialize(nullptr, "*:Info", log_file);
    Common::Log::Start();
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
    const std::filesystem::path log =
        std::filesystem::temp_directory_path() / "nxemu_test_crash_log.txt";
    std::filesystem::remove(log);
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
         {"last step", "Unhandled exception 0xc0000005", "reading 0x1230", "ntdll.dll", "#1 ",
          "test_crash_log.exe+0x"}) {
        if (text.find(expected) == std::string::npos) {
            std::printf("missing: %s\n", expected);
            ++failures;
        }
    }
    std::puts(failures == 0 && code == 0xC0000005 ? "PASS" : "FAIL");
    return failures != 0 || code != 0xC0000005;
}
