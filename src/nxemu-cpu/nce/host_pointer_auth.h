// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <sys/prctl.h>

#if defined(__ARM_FEATURE_PAC_DEFAULT)
#error "Return addresses signed before the keys are disabled would no longer authenticate"
#endif

namespace Core
{

// The emulated CPU runs with SCTLR_EL1.EnIA, EnIB, EnDA and EnDB clear, as the JIT does: PAC and AUT leave the pointer unchanged.
// Linux applies this to the calling thread and the threads it creates.
inline bool DisableHostPointerAuthKeys()
{
    constexpr unsigned long AddressKeys = PR_PAC_APIAKEY | PR_PAC_APIBKEY | PR_PAC_APDAKEY | PR_PAC_APDBKEY;
    constexpr unsigned long Disabled = 0;
    return prctl(PR_PAC_SET_ENABLED_KEYS, AddressKeys, Disabled, 0, 0) == 0;
}

} // namespace Core
