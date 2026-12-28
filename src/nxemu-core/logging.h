#pragma once
#include <nxemu-module-spec/base.h>

void LoggingSetup(const char * logFile = nullptr, const char * logFilter = nullptr);
void LoggingShutdown(void);

// Passed to each module: it forwards their messages and gives them the filter's levels.
IModuleLogger * LoggingModuleLogger();
