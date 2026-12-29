#pragma once

#include <nxemu-module-spec/base.h>

namespace Core
{
class System;
}

namespace Kernel::HleZstd
{
void HookFunctions(IFunctionHooks & functionHooks, Core::System & system);

// Release cached host ZSTD_DDict instances (call on process init/shutdown).
void Reset();
} // namespace Kernel::HleZstd
