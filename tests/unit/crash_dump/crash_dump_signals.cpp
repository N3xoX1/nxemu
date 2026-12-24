// Crashes child processes and checks the report that each one leaves.

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "yuzu_common/crash_dump.h"

// Stands in for the lock of the dynamic linker, held by a thread that crashed as well.
static volatile std::sig_atomic_t linker_locked = 0;

extern "C" int dladdr(const void* address, Dl_info* info)
#ifdef __GLIBC__
    noexcept
#endif
{
    while (linker_locked != 0) {
        pause();
    }
    using AddressInfoFn = int (*)(const void*, Dl_info*);
    static const AddressInfoFn next = reinterpret_cast<AddressInfoFn>(dlsym(RTLD_NEXT, "dladdr"));
    return next(address, info);
}

// An address that is easy to recognise.
[[gnu::noinline]] static void ReadBadAddress() {
    const volatile int* address = reinterpret_cast<const volatile int*>(0x1230);
    (void)*address;
}

[[gnu::noinline]] static int Overflow(int depth) {
    volatile char block[4096];
    block[0] = static_cast<char>(depth);
    return Overflow(depth + 1) + block[0];
}

static struct sigaction chained;
static void PassOn(int signal, siginfo_t* info, void* context) {
    chained.sa_sigaction(signal, info, context);
}

static void RunChild(const std::string& mode, const std::filesystem::path& directory) {
    const rlimit no_core{0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
    Common::PrepareCrashDumps(directory, "test version");
    if (mode == "access") {
        ReadBadAddress();
    } else if (mode == "thread") {
        std::thread(ReadBadAddress).join();
    } else if (mode == "chained") {
        // What the CPU backends do.
        struct sigaction action {};
        action.sa_sigaction = PassOn;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &action, &chained);
        ReadBadAddress();
    } else if (mode == "abort") {
        std::abort();
    } else if (mode == "sent") {
        kill(getpid(), SIGSEGV);
        sleep(5);
    } else if (mode == "stuck") {
        linker_locked = 1;
        ReadBadAddress();
    } else if (mode == "threads") {
        std::vector<std::thread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back(ReadBadAddress);
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
    } else if (mode == "overflow") {
        Overflow(0);
    }
}

int main(int argc, char** argv) {
    if (argc == 3) {
        RunChild(argv[1], argv[2]);
        return 0;
    }
    struct Case {
        std::string mode;
        std::vector<int> signals;
        std::vector<std::string> expected;
    };
    const std::vector<Case> cases{
        {"access", {SIGSEGV}, {"Signal SIGSEGV", "Fault address 0x1230\n", "#1 "}},
        {"thread", {SIGSEGV}, {"Signal SIGSEGV", "Fault address 0x1230\n", "#1 "}},
        {"chained", {SIGSEGV}, {"Signal SIGSEGV", "Fault address 0x1230\n", "#1 "}},
        {"threads", {SIGSEGV}, {"Signal SIGSEGV", "Fault address 0x1230\n", "#1 "}},
        // The end is still the one of the crash, and what comes before the symbols is there.
        {"stuck", {SIGSEGV}, {"Signal SIGSEGV", "Fault address 0x1230\n", "pc 0x"}},
        {"abort", {SIGABRT}, {"Signal SIGABRT", "#1 "}},
#ifdef __linux__
        {"sent", {SIGSEGV}, {"Signal SIGSEGV"}},
#endif
        {"overflow", {SIGSEGV, SIGBUS}, {"Signal SIG", "#40 "}},
    };
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("nxemu_test_crash_dump_" + std::to_string(getpid()));
    int failures = 0;
    for (const Case& test : cases) {
        const std::filesystem::path directory = root / test.mode;
        std::filesystem::create_directories(directory);
        // The oldest ones have to go, a file of another name has to stay.
        for (int i = 1; i <= 6; ++i) {
            std::ofstream(directory / ("nxemu_crash_20200101-00000" + std::to_string(i) + ".txt"));
        }
        std::ofstream(directory / "another.txt");
        const pid_t child = fork();
        if (child == 0) {
            execl(argv[0], argv[0], test.mode.c_str(), directory.c_str(), nullptr);
            _exit(127);
        }
        int status = 0;
        waitpid(child, &status, 0);
        const auto fail = [&](const std::string& reason) {
            std::printf("%s: %s\n", test.mode.c_str(), reason.c_str());
            ++failures;
        };
        bool ended = false;
        for (const int signal : test.signals) {
            ended |= WIFSIGNALED(status) && WTERMSIG(status) == signal;
        }
        if (!ended) {
            fail("wrong end, status " + std::to_string(status));
        }
        const std::filesystem::path report = Common::TakeNewCrashDump(directory);
        std::ifstream input(report);
        const std::string text{std::istreambuf_iterator<char>(input), {}};
        std::printf("--- %s: %s\n%s\n", test.mode.c_str(), report.c_str(), text.substr(0, 1500).c_str());
        for (const std::string& expected : test.expected) {
            if (text.find(expected) == std::string::npos) {
                fail("missing: " + expected);
            }
        }
        if (text.find("NXEmu test version\n") != 0 || (test.mode != "sent" && test.mode != "stuck" && text.find("test_crash_dump+0x") == std::string::npos)) {
            fail("no version or module");
        }
        if (!Common::TakeNewCrashDump(directory).empty()) {
            fail("reported twice");
        }
        if (std::filesystem::exists(directory / "nxemu_crash_20200101-000002.txt") ||
            !std::filesystem::exists(directory / "nxemu_crash_20200101-000003.txt") ||
            !std::filesystem::exists(directory / "another.txt")) {
            fail("wrong reports removed");
        }
    }
    std::filesystem::remove_all(root);
    std::puts(failures == 0 ? "PASS" : "FAIL");
    return failures != 0;
}
