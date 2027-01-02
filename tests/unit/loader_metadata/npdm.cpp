// SPDX-License-Identifier: GPL-2.0-or-later
// What the loader gives for a program from its NPDM: the SVC ids for native code execution and the
// remote memory size for the kernel.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "core/file_sys/program_metadata.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "nxemu-module-spec/system_loader.h"

namespace
{
constexpr uint32_t AciOffset = 0x80;
constexpr uint32_t AciSize = 0x80;
constexpr uint32_t AcidOffset = 0x100;
constexpr uint32_t AcidHeaderSize = 0x240;
constexpr uint32_t FileAccessControlSize = 0x2C;
constexpr uint32_t Rsa2048AcidMagic = 0x200;
constexpr uint32_t Rsa3072AcidMagic = 0x300;
constexpr uint32_t RemoteMemorySize = 0x06000000;

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

void Put32(std::vector<uint8_t> & bytes, size_t offset, uint32_t value)
{
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

std::vector<uint8_t> MinimalNpdm(uint32_t acid_magic, uint32_t remote_memory_size)
{
    const uint32_t signature_growth = acid_magic - Rsa2048AcidMagic;
    const uint32_t fac_offset = AcidHeaderSize + signature_growth;
    const uint32_t acid_size = fac_offset + FileAccessControlSize;
    std::vector<uint8_t> bytes(AcidOffset + acid_size);
    std::memcpy(bytes.data(), "META", 4);
    Put32(bytes, 0x10, remote_memory_size);
    Put32(bytes, 0x70, AciOffset);
    Put32(bytes, 0x74, AciSize);
    Put32(bytes, 0x78, AcidOffset);
    Put32(bytes, 0x7C, acid_size);

    std::memcpy(bytes.data() + AciOffset, "ACI0", 4);
    Put32(bytes, AciOffset + 0x20, 0x40);
    Put32(bytes, AciOffset + 0x24, 0x1C);
    Put32(bytes, AciOffset + 0x28, 0x60);
    Put32(bytes, AciOffset + 0x30, 0x60);

    const size_t acid = AcidOffset + signature_growth;
    std::memcpy(bytes.data() + AcidOffset + acid_magic, "ACID", 4);
    Put32(bytes, acid + 0x218, 0xFFFFFFFF);
    Put32(bytes, acid + 0x21C, 0xFFFFFFFF);
    Put32(bytes, acid + 0x220, fac_offset);
    Put32(bytes, acid + 0x224, FileAccessControlSize);
    Put32(bytes, acid + 0x228, fac_offset);
    Put32(bytes, acid + 0x230, fac_offset);
    return bytes;
}

FileSys::ProgramMetadata Load(uint32_t acid_magic, uint32_t remote_memory_size)
{
    FileSys::ProgramMetadata metadata;
    const FileSys::VirtualFile file = std::make_shared<FileSys::VectorVfsFile>(MinimalNpdm(acid_magic, remote_memory_size));
    Check(metadata.Load(file) == LoaderResultStatus::Success, "NPDM loads");
    return metadata;
}
} // namespace

int main()
{
    Check(Load(Rsa2048AcidMagic, 0).GetMaxSvcId() == 0x7F, "a Switch 1 program calls SVC ids up to 0x7F");
    Check(Load(Rsa3072AcidMagic, 0).GetMaxSvcId() == 0xBF, "a Switch 2 program calls SVC ids up to 0xBF");
    Check(FileSys::ProgramMetadata::GetDefault().GetMaxSvcId() == 0x7F, "homebrew without an NPDM calls SVC ids up to 0x7F");

    Check(Load(Rsa3072AcidMagic, RemoteMemorySize).GetRemoteMemorySize() == RemoteMemorySize, "an RSA-3072 NPDM gives its remote memory size");
    Check(Load(Rsa3072AcidMagic, 0).GetRemoteMemorySize() == 0, "an RSA-3072 NPDM can ask for no remote memory");
    Check(Load(Rsa2048AcidMagic, RemoteMemorySize).GetRemoteMemorySize() == -1, "those bytes are reserved in an RSA-2048 NPDM");
    Check(FileSys::ProgramMetadata::GetDefault().GetRemoteMemorySize() == -1, "homebrew without an NPDM has no remote memory");
    std::puts("PASS: SVC ids up to 0x7F for Switch 1 programs and homebrew, 0xBF for Switch 2; remote memory size");
    return 0;
}
