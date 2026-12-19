#pragma once
#include <nxemu-module-spec/base.h>

namespace Common
{

// Called from ModuleInitialize: app directory, logging, Android file access, and asserts reported to the core.
bool SetupModule(const ModuleInterfaces & interfaces);

// Called from ModuleCleanup.
void CleanupModule();

} // namespace Common
