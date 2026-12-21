#pragma once
#include "common/path.h"
#include <cstdint>
#include <string>

struct CoreSettings
{
    bool debugSettingsEnabled;
    bool ShowLogConsole;
    std::string LogFilter;
    bool useDebugAsserts;
    Path baseDir;
    Path appDir;
    Path configDir;
    Path moduleDir;
    std::string moduleDirValue;
    std::string gameDefaultsFile;
    std::string moduleLoader;
    std::string moduleCpu;
    std::string moduleVideo;
    std::string moduleOs;
    std::string moduleInput;
    std::string moduleAudio;
    std::string gpuHookLibDir;
    std::string gpuCustomDriverDir;
    std::string gpuCustomDriverName;
    std::string gpuFileRedirectDir;
    int32_t languageIndex;
};

extern CoreSettings coreSettings;

void SetupCoreSetting(void);
void SaveCoreSetting(void);