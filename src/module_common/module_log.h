#pragma once
#include <nxemu-module-spec/base.h>

// Sends the module's log messages to the core, which owns the log filter.
void StartModuleLog(IModuleLogger * logger);

// Copies the core's level for each log class into the table the LOG_* macros check.
void UpdateModuleLogLevels();
