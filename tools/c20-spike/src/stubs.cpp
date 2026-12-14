// C2.0 spike: the x64 disassembler (Zydis) is not linked.
#include <string>
#include <vector>

namespace Dynarmic::Common {
void DumpDisassembledX64(const void*, size_t) {}
std::vector<std::string> DisassembleX64(const void*, size_t) {
    return {};
}
}  // namespace Dynarmic::Common
