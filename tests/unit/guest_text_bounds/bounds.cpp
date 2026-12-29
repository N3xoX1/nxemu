// SPDX-License-Identifier: GPL-2.0-or-later
// Inputs that end before what they announce. ASSERT only logs in a release build, so each of these
// read past the end of its buffer:
// - parcel: a binder parcel whose header or interface token is longer than the parcel.
// - hex: hexadecimal text shorter than the array it fills.
// - ips: an IPSwitch text whose offset flag has no value, and IPS files cut at every length.
// Build with AddressSanitizer to see the old reads. An optional argument runs only the section of
// that name.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "common/asserts.h"
#include "common/hex_util.h"
#include "core/file_sys/ips_layer.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "nxemu-os/core/hle/service/nvnflinger/parcel.h"

// As in a release build: an assert that fails goes on
void assert_fail_impl(const char*, uint32_t, const char*, const char*) {}
[[noreturn]] void unreachable_impl(const char*, uint32_t, const char*, const char*) {
    std::abort();
}

namespace {
unsigned failures{};
void Check(bool ok, const std::string& label) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", label.c_str());
    }
}

/// The words in a heap block of exactly their size
std::vector<uint8_t> Bytes(const std::vector<uint32_t>& words) {
    std::vector<uint8_t> bytes(words.size() * 4);
    std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

void Parcel() {
    using Service::android::InputParcel;
    {
        // data size, data offset, objects size and offset; then the token "ab" and a value
        const std::vector<uint8_t> bytes{
            Bytes({24, 16, 0, 0, 0x100, 2, u'a' | u'b' << 16, 0, 0x12345678})};
        InputParcel parcel{bytes};
        Check(parcel.Read<uint32_t>() == 0x12345678, "a valid parcel reads its value");
        Check(parcel.Read<uint64_t>() == 0, "a value past the end reads zero");
    }
    for (size_t size = 0; size <= 28; ++size) {
        std::vector<uint8_t> bytes{Bytes({24, 16, 0, 0, 0x100, 2, u'a' | u'b' << 16})};
        bytes.resize(size);
        bytes.shrink_to_fit();
        InputParcel parcel{bytes};
        Check(parcel.Read<uint32_t>() == 0, "parcel cut at " + std::to_string(size));
    }
    // Too short for a header, with a zero where the offset of the data would be.
    for (size_t size = 13; size < 16; ++size) {
        std::vector<uint8_t> bytes(size, 0x7F);
        std::fill_n(bytes.begin() + 4, 4, uint8_t{0});
        InputParcel parcel{bytes};
        Check(parcel.Read<uint8_t>() == 0, "header cut at " + std::to_string(size));
    }
    for (const uint32_t length : {0x100U, 0x7FFFFFFFU, 0xFFFFFFFFU}) {
        const std::vector<uint8_t> bytes{Bytes({24, 16, 0, 0, 0x100, length, 0x610061})};
        InputParcel parcel{bytes};
        Check(parcel.Read<uint32_t>() == 0, "token of length " + std::to_string(length));
    }
    for (const uint32_t offset : {28U, 0x1000U, 0xFFFFFFFFU}) {
        const std::vector<uint8_t> bytes{Bytes({24, offset, 0, 0, 0x100, 0, 0})};
        InputParcel parcel{bytes};
        Check(parcel.Read<uint32_t>() == 0, "data at " + std::to_string(offset));
    }
}

void Hex() {
    const std::array<uint8_t, 4> full{Common::HexStringToArray<4>("0123abCD")};
    Check(full == std::array<uint8_t, 4>{0x01, 0x23, 0xAB, 0xCD}, "a complete text");
    for (size_t size = 0; size < 8; ++size) {
        const std::unique_ptr<char[]> text{std::make_unique<char[]>(size + 1)};
        std::memcpy(text.get(), "0123abCD", size);
        const std::array<uint8_t, 4> out{Common::HexStringToArray<4>(std::string_view{text.get(), size})};
        Check(out == std::array<uint8_t, 4>{}, "text of " + std::to_string(size) + " characters");
    }
}

FileSys::VirtualFile File(const std::string& text) {
    return std::make_shared<FileSys::VectorVfsFile>(std::vector<uint8_t>(text.begin(), text.end()));
}

void Ips() {
    const FileSys::VirtualFile input{File(std::string(64, '\0'))};
    const auto apply{[&](const std::string& text) {
        const FileSys::IPSwitchCompiler compiler{File(text)};
        return compiler.Apply(input);
    }};
    const std::string head{"@nsobid-0123456789abcdef\n"};
    // Offsets count from the header of the file, 0x100 bytes before the code
    const FileSys::VirtualFile patched{apply(head + "@flag offset_shift 0x10\n@enabled\n00000000 1122\n@stop\n")};
    Check(patched != nullptr && patched->ReadBytes(2, 0x10) == std::vector<uint8_t>{0x11, 0x22},
          "the offset flag moves the patch");
    // Ending with the flag's name, or with its space only
    for (const char* flag : {"@flag offset_shift ", "@flag offset_shift", "@flag ", "@flag"}) {
        for (const char* end : {"", "\n", "\n@enabled\n00000000 1122\n@stop\n"}) {
            (void)apply(head + flag + end);
        }
    }
    std::string ips{"PATCH"};
    ips += std::string{"\x00\x00\x04\x00\x02\x33\x44", 7};         // two bytes at 4
    ips += std::string{"\x00\x00\x08\x00\x00\x00\x03\x55", 8};     // 0x55 three times at 8
    ips += "EOF";
    const FileSys::VirtualFile result{FileSys::PatchIPS(input, File(ips))};
    Check(result != nullptr && result->ReadBytes(2, 4) == std::vector<uint8_t>{0x33, 0x44} &&
              result->ReadBytes(3, 8) == std::vector<uint8_t>(3, 0x55),
          "a complete IPS file applies");
    for (size_t size = 0; size < ips.size(); ++size) {
        Check(FileSys::PatchIPS(input, File(ips.substr(0, size))) == nullptr,
              "IPS cut at " + std::to_string(size) + " is refused");
    }
}
} // Anonymous namespace

int main(int argc, char** argv) {
    const std::string_view only{argc > 1 ? argv[1] : ""};
    if (only.empty() || only == "parcel") {
        Parcel();
    }
    if (only.empty() || only == "hex") {
        Hex();
    }
    if (only.empty() || only == "ips") {
        Ips();
    }
    if (failures != 0) {
        std::printf("%u checks failed\n", failures);
        return 1;
    }
    std::puts("ok");
    return 0;
}
