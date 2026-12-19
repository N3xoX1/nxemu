// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <dlfcn.h>

#include "common/dynamic_library.h"
#include "yuzu_common/scope_exit.h"
#include "nce/signal_chain.h"
#include "yuzu_common/assert_format.h"

namespace Common {

template <typename T>
T* LookupLibcSymbol(const char* name) {
    DynamicLibrary provider;
#if defined(__BIONIC__)
    if (!provider.Open("libc.so")) {
        UNREACHABLE_MSG("Failed to open libc!");
    }
#else
    // For other operating environments, we assume the symbol is not overridden.
    provider.OpenProgram();
#endif

    T* sym = nullptr;
    if (!provider.GetSymbol(name, &sym)) {
        sym = reinterpret_cast<T*>(dlsym(RTLD_DEFAULT, name));
    }
    if (sym == nullptr) {
        UNREACHABLE_MSG("Unable to find symbol {}!", name);
    }

    return sym;
}

int SigAction(int signum, const struct sigaction* act, struct sigaction* oldact) {
    static auto libc_sigaction = LookupLibcSymbol<decltype(sigaction)>("sigaction");
    return libc_sigaction(signum, act, oldact);
}

} // namespace Common
