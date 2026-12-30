#pragma once
#include <common/json.h>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class SettingsStore;

struct CliSettingOverride
{
    std::string section;
    std::string keyPath;
    JsonValue value;
};

struct CliOptions
{
    // Priority 1: essential frontend launch options
    std::string gamePath;
    std::optional<bool> fullscreen; // true = -f/--fullscreen, false = --windowed
    bool exitOnStop = false;
    bool exitOnError = false;
    bool showHelp = false;
    bool showVersion = false;

    // Priority 2: per-launch configuration and overrides
    std::string configFile;
    std::string userDir;
    std::optional<int32_t> userIndex;
    std::optional<int32_t> programIndex;
    bool noConfirmStop = false;
    std::string recordInputs;
    std::string replayInputs;
    bool stopAfterReplay = false;
    std::vector<CliSettingOverride> settingOverrides;

    // Priority 3: automation and diagnostics
    std::string logFilter;
    std::string logFile;
    std::optional<int32_t> audioVolume;
    bool headless = false;
    bool listGames = false;

    // Existing NXShader flags
    std::string nxshaderImport;
    std::string nxshaderGameRoot;
    std::string nxshaderRecord;
};

struct CliParseResult
{
    bool ok = true;
    std::string error;
    CliOptions options;
};

CliParseResult ParseCliArguments(int argc, const char * const * argv);
JsonValue ParseCliSettingValue(const std::string & raw);
std::string FormatCliHelp(const char * programName);
void ApplyCliSettingsOverrides(const CliOptions & options, SettingsStore & store);
