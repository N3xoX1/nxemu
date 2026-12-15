// C2.0 spike: the x64 disassembler (Zydis), the settings and the recompiler log are not linked.
#include <string>
#include <vector>

#include "cpu_settings.h"
#include "recompiler_log.h"

CpuSettings cpuSettings{};

bool RecompilerLog::CanRecord() {
    return false;
}

namespace Dynarmic::Common {
void DumpDisassembledX64(const void*, size_t) {}
std::vector<std::string> DisassembleX64(const void*, size_t) {
    return {};
}
}  // namespace Dynarmic::Common
