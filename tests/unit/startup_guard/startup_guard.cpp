// A start that fails is followed by one without Vulkan layers, whose result decides the next ones.

#include <cstdio>
#include <filesystem>

#include "nxemu/ui/host/startup_guard.h"

static int failures = 0;

static void Start(const std::filesystem::path& file, const char* version, bool works,
                  bool expect_failed, bool expect_layers_off, int line) {
    StartupGuard guard(file, version);
    guard.Begin();
    if (guard.PreviousFailed() != expect_failed || guard.LayersOff() != expect_layers_off) {
        std::printf("line %d: previous failed %d, layers off %d\n", line, guard.PreviousFailed(),
                    guard.LayersOff());
        ++failures;
    }
    if (works) {
        guard.Completed();
        guard.Completed();
    }
}
#define START(...) Start(file, __VA_ARGS__, __LINE__)

int main() {
    const std::filesystem::path file =
        std::filesystem::temp_directory_path() / "nxemu_test_startup_guard.txt";
    std::filesystem::remove(file);

    // Starts that work change nothing and leave no file.
    START("1", true, false, false);
    START("1", true, false, false);
    if (std::filesystem::exists(file)) {
        std::puts("a file is left after a start that worked");
        ++failures;
    }

    // The layers are the cause: they stay off, until another version.
    START("1", false, false, false);
    START("1", true, true, true);
    START("1", true, false, true);
    START("2", true, false, false);

    // The layers are not the cause: starts with and without them alternate.
    START("2", false, false, false);
    START("2", false, true, true);
    START("2", false, true, false);
    START("2", true, true, true);

    // A failure of another version says nothing about this one.
    START("2", false, false, true);
    START("3", true, false, false);

    std::filesystem::remove(file);
    std::puts(failures == 0 ? "PASS" : "FAIL");
    return failures != 0;
}
