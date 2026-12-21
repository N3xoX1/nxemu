// SPDX-License-Identifier: GPL-3.0-or-later

// BCAT directory and file names are the bytes before the first NUL. Bytes after it are not part of
// the name: before, a name followed by stale bytes was refused, and the game could not open its
// delivery cache.

#include <cstdio>
#include <cstring>
#include <string>

#include "core/hle/service/bcat/bcat_util.h"

namespace {
unsigned failures{};

std::array<char, 0x20> Name(const char* text, size_t size, char fill = '\0') {
    std::array<char, 0x20> name;
    name.fill(fill);
    std::memcpy(name.data(), text, size);
    return name;
}

void Expect(bool valid, const std::array<char, 0x20>& name, bool directory, const char* label) {
    using namespace Service::BCAT;
    const Result result{directory ? VerifyNameValidDir(name) : VerifyNameValidFile(name)};
    if (result.IsSuccess() != valid) {
        ++failures;
        std::printf("FAIL: %s\n", label);
    }
}
} // namespace

int main() {
    Expect(true, Name("dir_1-a", 8), true, "directory name");
    Expect(true, Name("file_1.bin", 11), false, "file name");
    Expect(true, Name("dir", 4, 'x'), true, "directory name with stale bytes after the NUL");
    Expect(true, Name("file.bin", 9, '#'), false, "file name with stale bytes after the NUL");
    Expect(true, Name("abcdefghijklmnopqrstuvwxyz01234", 32), true, "31 characters");
    Expect(false, Name("abcdefghijklmnopqrstuvwxyz012345", 32), true, "no NUL");
    Expect(false, Name("", 1), true, "empty name");
    Expect(false, Name("", 1, 'x'), true, "empty name with stale bytes");
    Expect(false, Name("dir.x", 6), true, "period in a directory name");
    Expect(false, Name("file-x", 7), false, "hyphen in a file name");
    Expect(false, Name("a b", 4), false, "space in a name");
    if (failures != 0) {
        std::printf("bcat names: %u failures\n", failures);
        return 1;
    }
    std::printf("bcat names: all checks passed\n");
    return 0;
}
