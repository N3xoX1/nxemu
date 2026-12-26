#include "cli_options.h"
#include "startup_checks.h"
#include "settings/ui_settings.h"
#include <common/path.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <nxemu-core/app_init.h>
#include <nxemu-core/settings/core_settings.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-core/version.h>
#include <string>
#include <vector>
#include <yuzu_common/fs/path_util.h>
#include <nxemu/ui/ui_application.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif
#ifdef __APPLE__
#include <sys/resource.h>
#endif

#ifdef _WIN32
extern "C"
{
    __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;       // NVIDIA
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1; // AMD
}
#endif

#ifdef __APPLE__
// Apps started from Finder inherit a soft limit of 256 open files, which a
// firmware install (one open file per NCA) exceeds.
static void RaiseOpenFileLimit()
{
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
    {
        return;
    }
    const rlim_t wanted = 10240; // OPEN_MAX, the most macOS accepts here
    const rlim_t target = limit.rlim_max == RLIM_INFINITY || limit.rlim_max > wanted ? wanted : limit.rlim_max;
    if (limit.rlim_cur < target)
    {
        limit.rlim_cur = target;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
}
#endif

#ifdef _WIN32
// SDL tags each window with a "SDL_WindowData" property, whose global atom is
// deleted again when the last window closes. Windows hands a freed atom slot
// to the free list of whichever CPU freed it, so every start and exit moves a
// slot between CPUs; after enough runs some CPUs have none left and SetProp,
// and with it window creation, fails on them until the next logon. Holding a
// reference that is never released keeps the atom alive across runs.
static void PinSdlWindowAtom()
{
    GlobalAddAtomW(L"SDL_WindowData");
}

// A GUI subsystem executable has no console unless its standard streams were
// redirected. Attach to the caller's console only for streams that are not
// already bound, so both interactive terminals and piped frontends work.
// Returns true when stderr is usable (already bound or attached to a console).
static bool AttachParentConsoleIfNeeded()
{
    const bool stdoutBound = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_UNKNOWN;
    const bool stderrBound = GetFileType(GetStdHandle(STD_ERROR_HANDLE)) != FILE_TYPE_UNKNOWN;
    if (stdoutBound && stderrBound)
    {
        return true;
    }
    if (!AttachConsole(ATTACH_PARENT_PROCESS))
    {
        return stderrBound;
    }
    FILE * stream = nullptr;
    if (!stdoutBound)
    {
        freopen_s(&stream, "CONOUT$", "w", stdout);
    }
    if (!stderrBound)
    {
        freopen_s(&stream, "CONOUT$", "w", stderr);
    }
    return true;
}

static void ShowWindowsErrorBox(const std::string & message)
{
    const int size = MultiByteToWideChar(CP_UTF8, 0, message.c_str(), -1, nullptr, 0);
    std::wstring wide(size > 1 ? static_cast<size_t>(size - 1) : 0, L'\0');
    if (size > 1)
    {
        MultiByteToWideChar(CP_UTF8, 0, message.c_str(), -1, wide.data(), size);
    }
    MessageBoxW(nullptr, wide.c_str(), L"NXEmu", MB_OK | MB_ICONERROR);
}
#endif

#ifndef __APPLE__
// NVIDIA's driver keeps 1 GiB of compiled shaders and drops the rest. A large game
// prepared in full goes past that, and what was dropped compiles again at every start.
// The driver reads this when it loads, and no other driver does. It is only a ceiling:
// the disk space is used as games need it. A value set by the player is left alone.
static void RaiseDriverShaderCacheLimit()
{
    constexpr char name[] = "__GL_SHADER_DISK_CACHE_SIZE";
    constexpr char tenGiB[] = "10737418240";
    if (std::getenv(name) != nullptr)
    {
        return;
    }
#ifdef _WIN32
    _putenv_s(name, tenGiB);
#else
    setenv(name, tenGiB, 0);
#endif
}
#endif

static int RunApplication(int argc, char ** argv)
{
#ifndef __APPLE__
    // Before anything loads Vulkan, the probing child included.
    RaiseDriverShaderCacheLimit();
#endif
#ifdef _WIN32
    PinSdlWindowAtom();
#endif
#ifdef __APPLE__
    RaiseOpenFileLimit();
#endif
    // The process may be the child that probes Vulkan for another instance.
    bool isChild = false;
    if (CheckEnvVars(&isChild))
    {
        return 0;
    }

    const CliParseResult parsed = ParseCliArguments(argc, argv);
    if (!parsed.ok)
    {
#ifdef _WIN32
        const bool hasStderr = AttachParentConsoleIfNeeded();
#endif
        std::cerr << "NXEmu: " << parsed.error << '\n';
#ifdef _WIN32
        if (!hasStderr)
        {
            ShowWindowsErrorBox(parsed.error);
        }
#endif
        return 1;
    }
    if (parsed.options.showHelp)
    {
#ifdef _WIN32
        AttachParentConsoleIfNeeded();
#endif
        std::cout << FormatCliHelp(argc > 0 ? argv[0] : "nxemu");
        return 0;
    }
    if (parsed.options.showVersion)
    {
#ifdef _WIN32
        AttachParentConsoleIfNeeded();
#endif
        std::cout << "NXEmu " << VER_FILE_VERSION_STR << '\n';
        return 0;
    }
    if (parsed.options.listGames || parsed.options.exitOnError || parsed.options.headless)
    {
#ifdef _WIN32
        AttachParentConsoleIfNeeded();
#endif
    }

    ApplyCliSettingsOverrides(parsed.options, SettingsStore::GetInstance());

    const std::string appDir = parsed.options.userDir.empty()
                                   ? Common::FS::GetYuzuPathString(Common::FS::YuzuPath::YuzuDir)
                                   : parsed.options.userDir;
    const char * configFile = parsed.options.configFile.empty() ? nullptr : parsed.options.configFile.c_str();
    const char * logFile = parsed.options.logFile.empty() ? nullptr : parsed.options.logFile.c_str();
    const char * logFilter = parsed.options.logFilter.empty() ? nullptr : parsed.options.logFilter.c_str();

    if (!AppInit(Path(Path::MODULE_DIRECTORY), appDir.c_str(), configFile, logFile, logFilter))
    {
        std::cerr << "NXEmu: failed to initialize application settings.\n";
        AppCleanup();
        return 1;
    }
    SetupUISetting();
    const auto exeDir = Common::FS::GetExeDirectory();
    const bool bundled = exeDir.filename() == "MacOS" && exeDir.parent_path().filename() == "Contents";
    const auto modules = bundled ? exeDir.parent_path() / "Frameworks/modules" : exeDir / "modules";
    if (std::filesystem::is_directory(modules))
    {
        coreSettings.moduleDir = Path(Common::FS::PathToUTF8String(modules), "");
    }
    const int result = RunUiApplication(argc, argv, parsed.options);
    AppCleanup();
    return result;
}

#ifdef _WIN32
// The manifest (windows/nxemu.manifest) makes the ANSI code page UTF-8, which
// makes __argv UTF-8 as the rest of the application expects. Windows versions
// older than 10 1903 ignore it and hand over __argv in the local ANSI code page,
// where a name such as "Pokémon" is not valid UTF-8. Rebuild the arguments from
// the UTF-16 command line then.
static std::vector<std::string> CommandLineToUtf8()
{
    std::vector<std::string> args;
    int count = 0;
    wchar_t ** wideArgs = CommandLineToArgvW(GetCommandLineW(), &count);
    if (wideArgs == nullptr)
    {
        return args;
    }
    for (int i = 0; i < count; ++i)
    {
        const int size = WideCharToMultiByte(CP_UTF8, 0, wideArgs[i], -1, nullptr, 0, nullptr, nullptr);
        std::string arg(size > 1 ? static_cast<size_t>(size - 1) : 0, '\0');
        if (size > 1)
        {
            WideCharToMultiByte(CP_UTF8, 0, wideArgs[i], -1, arg.data(), size, nullptr, nullptr);
        }
        args.push_back(std::move(arg));
    }
    LocalFree(wideArgs);
    return args;
}

int WINAPI WinMain(_In_ HINSTANCE /*hInstance*/, _In_opt_ HINSTANCE /*hPrevInstance*/, _In_ LPSTR /*lpszArgs*/, _In_ int /*nWinMode*/)
{
    if (GetACP() == CP_UTF8)
    {
        return RunApplication(__argc, __argv);
    }
    std::vector<std::string> args = CommandLineToUtf8();
    if (args.empty())
    {
        return RunApplication(__argc, __argv);
    }
    std::vector<char *> argv;
    for (std::string & arg : args)
    {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    return RunApplication(static_cast<int>(args.size()), argv.data());
}
#else
int main(int argc, char * argv[])
{
    return RunApplication(argc, argv);
}
#endif
