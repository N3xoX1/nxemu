// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include "loader_settings.h"
#include "system_loader.h"
#include <nxemu-module-spec/operating_system.h>
#include <nxemu-module-spec/system_loader.h>
#include "yuzu_common/common_funcs.h"
#include <array>
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-module-spec/cpu.h>
#include "common/interface_pointer.h"
#include "common/interface_pointer_def.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/file_sys/filesystem.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/program_metadata.h"
#include "core/hle/kernel/code_set.h"
#include "core/hle/kernel/k_thread.h"
#include "core/loader/nro.h"
#include "core/loader/nso.h"
#include "core/memory.h"

extern IModuleSettings * g_settings;

using IPatchCollectionPtr = InterfacePtr<IPatchCollection>;

namespace Loader {

struct NroSegmentHeader {
    u32_le offset;
    u32_le size;
};
static_assert(sizeof(NroSegmentHeader) == 0x8, "NroSegmentHeader has incorrect size.");

struct NroHeader {
    INSERT_PADDING_BYTES(0x4);
    u32_le module_header_offset;
    uint32_t magic_ext1;
    uint32_t magic_ext2;
    u32_le magic;
    INSERT_PADDING_BYTES(0x4);
    u32_le file_size;
    INSERT_PADDING_BYTES(0x4);
    std::array<NroSegmentHeader, 3> segments; // Text, RoData, Data (in that order)
    u32_le bss_size;
    INSERT_PADDING_BYTES(0x44);
};
static_assert(sizeof(NroHeader) == 0x80, "NroHeader has incorrect size.");

struct ModHeader {
    u32_le magic;
    u32_le dynamic_offset;
    u32_le bss_start_offset;
    u32_le bss_end_offset;
    u32_le unwind_start_offset;
    u32_le unwind_end_offset;
    u32_le module_offset; // Offset to runtime-generated module object. typically equal to .bss base
};
static_assert(sizeof(ModHeader) == 0x1c, "ModHeader has incorrect size.");

struct AssetSection {
    u64_le offset;
    u64_le size;
};
static_assert(sizeof(AssetSection) == 0x10, "AssetSection has incorrect size.");

struct AssetHeader {
    u32_le magic;
    u32_le format_version;
    AssetSection icon;
    AssetSection nacp;
    AssetSection romfs;
};
static_assert(sizeof(AssetHeader) == 0x38, "AssetHeader has incorrect size.");

AppLoader_NRO::AppLoader_NRO(FileSys::VirtualFile file_) : AppLoader(std::move(file_))
{
    NroHeader nro_header{};
    if (file->ReadObject(&nro_header) != sizeof(NroHeader))
    {
        return;
    }

    if (file->GetSize() >= nro_header.file_size + sizeof(AssetHeader))
    {
        const uint64_t offset = nro_header.file_size;
        AssetHeader asset_header{};
        if (file->ReadObject(&asset_header, offset) != sizeof(AssetHeader))
        {
            return;
        }

        if (asset_header.format_version != 0) 
        {
            LOG_WARNING(Loader, "NRO Asset Header has format {}, currently supported format is 0. If strange glitches occur with metadata, check NRO assets.", asset_header.format_version);
        }

        if (asset_header.magic != Common::MakeMagic('A', 'S', 'E', 'T'))
        {
            return;
        }

        if (asset_header.nacp.size > 0)
        {
            nacp = std::make_unique<FileSys::NACP>(std::make_shared<FileSys::OffsetVfsFile>(file, asset_header.nacp.size, offset + asset_header.nacp.offset, "Control.nacp"));
        }

        if (asset_header.romfs.size > 0)
        {
            romfs = std::make_shared<FileSys::OffsetVfsFile>(file, asset_header.romfs.size, offset + asset_header.romfs.offset, "game.romfs");
        }

        if (asset_header.icon.size > 0)
        {
            icon_data = file->ReadBytes(asset_header.icon.size, offset + asset_header.icon.offset);
        }
    }
}

AppLoader_NRO::~AppLoader_NRO() = default;

LoaderFileType AppLoader_NRO::IdentifyType(const FileSys::VirtualFile & nro_file)
{
    // Read NSO header
    NroHeader nro_header{};
    if (sizeof(NroHeader) != nro_file->ReadObject(&nro_header))
    {
        return LoaderFileType::Error;
    }
    if (nro_header.magic == Common::MakeMagic('N', 'R', 'O', '0'))
    {
        return LoaderFileType::NRO;
    }
    return LoaderFileType::Error;
}

bool AppLoader_NRO::IsHomebrew()
{
    // Read NSO header
    NroHeader nro_header{};
    if (sizeof(NroHeader) != file->ReadObject(&nro_header)) 
    {
        return false;
    }
    return nro_header.magic_ext1 == Common::MakeMagic('H', 'O', 'M', 'E') && nro_header.magic_ext2 == Common::MakeMagic('B', 'R', 'E', 'W');
}

static constexpr uint32_t PageAlignSize(uint32_t size)
{
    constexpr std::size_t YUZU_PAGEBITS = 12;
    constexpr uint64_t YUZU_PAGESIZE = 1ULL << YUZU_PAGEBITS;
    constexpr uint64_t YUZU_PAGEMASK = YUZU_PAGESIZE - 1;
    return static_cast<uint32_t>((size + YUZU_PAGEMASK) & ~YUZU_PAGEMASK);
}

static bool LoadNroImpl(Systemloader & loader, ISystemModules & modules, const std::vector<uint8_t> & data, uint64_t & baseAddress, uint64_t & processID)
{
    if (data.size() < sizeof(NroHeader))
    {
        return false;
    }

    // Read NSO header
    NroHeader nro_header{};
    std::memcpy(&nro_header, data.data(), sizeof(NroHeader));
    if (nro_header.magic != Common::MakeMagic('N', 'R', 'O', '0'))
    {
        return false;
    }

    // Every size and offset comes from the header. The page aligned sizes below have to fit 32 bits.
    constexpr uint64_t MaxImageSize = 0xFFFFF000;
    if (nro_header.file_size < sizeof(NroHeader) || nro_header.file_size > data.size() || nro_header.file_size > MaxImageSize)
    {
        LOG_ERROR(Loader, "NRO size {:#x} does not fit the file ({:#x} bytes)", uint32_t{nro_header.file_size}, data.size());
        return false;
    }

    // Build program image
    Kernel::CodeSet codeset;
    Kernel::PhysicalMemory & program_image(codeset.memory);
    program_image.resize(PageAlignSize(nro_header.file_size));
    std::memcpy(program_image.data(), data.data(), nro_header.file_size);

    for (std::size_t i = 0; i < nro_header.segments.size(); ++i)
    {
        const uint64_t segment_end = uint64_t{nro_header.segments[i].offset} + nro_header.segments[i].size;
        if (segment_end > nro_header.file_size)
        {
            LOG_ERROR(Loader, "NRO segment {} ends at {:#x}, outside the image", i, segment_end);
            return false;
        }
        codeset.segments[i].addr = nro_header.segments[i].offset;
        codeset.segments[i].offset = nro_header.segments[i].offset;
        codeset.segments[i].size = PageAlignSize(nro_header.segments[i].size);
    }

    if (!loaderSettings.programArguments.empty())
    {
        const std::string & arg_data = loaderSettings.programArguments;
        if (arg_data.size() > NSO_ARGUMENT_DATA_ALLOCATION_SIZE - sizeof(NSOArgumentHeader))
        {
            LOG_ERROR(Loader, "Program arguments are longer than {} bytes", NSO_ARGUMENT_DATA_ALLOCATION_SIZE - sizeof(NSOArgumentHeader));
            return false;
        }
        codeset.DataSegment().size += NSO_ARGUMENT_DATA_ALLOCATION_SIZE;
        NSOArgumentHeader args_header{NSO_ARGUMENT_DATA_ALLOCATION_SIZE, static_cast<u32_le>(arg_data.size()), {}};
        const size_t end_offset = program_image.size();
        program_image.resize(static_cast<uint32_t>(program_image.size()) + NSO_ARGUMENT_DATA_ALLOCATION_SIZE);
        std::memcpy(program_image.data() + end_offset, &args_header, sizeof(NSOArgumentHeader));
        std::memcpy(program_image.data() + end_offset + sizeof(NSOArgumentHeader), arg_data.data(), arg_data.size());
    }

    // The size in the NRO header includes the padding before .bss. The one in the MOD0 section does not.
    if (nro_header.bss_size > MaxImageSize)
    {
        LOG_ERROR(Loader, "NRO .bss is too large ({:#x})", uint32_t{nro_header.bss_size});
        return false;
    }
    uint32_t bss_size{PageAlignSize(nro_header.bss_size)};

    // Read MOD header
    ModHeader mod_header{};
    if (uint64_t{nro_header.module_header_offset} + sizeof(ModHeader) <= program_image.size())
    {
        std::memcpy(&mod_header, program_image.data() + nro_header.module_header_offset, sizeof(ModHeader));
    }

    const bool has_mod_header{mod_header.magic == Common::MakeMagic('M', 'O', 'D', '0') && mod_header.bss_end_offset >= mod_header.bss_start_offset};
    if (has_mod_header && mod_header.bss_end_offset - mod_header.bss_start_offset <= MaxImageSize)
    {
        // Resize program image to include .bss section and page align each section
        bss_size = (std::max)(bss_size, PageAlignSize(mod_header.bss_end_offset - mod_header.bss_start_offset));
    }
    if (uint64_t{program_image.size()} + bss_size > MaxImageSize)
    {
        LOG_ERROR(Loader, "NRO image is too large ({:#x} + {:#x})", program_image.size(), bss_size);
        return false;
    }

    codeset.DataSegment().size += bss_size;
    program_image.resize(static_cast<uint32_t>(program_image.size()) + bss_size);
    uint32_t image_size = (uint32_t)program_image.size();

    g_settings->SetBool(NXCoreSetting::Is64BitProgram, false);
    g_settings->SetBool(NXCoreSetting::Has36BitAddressSpace, false);
    g_settings->SetBool(NXCoreSetting::Has39BitAddressSpace, true);
    g_settings->SetBool(NXCoreSetting::Is64BitProgram, true);
    const FileSys::ProgramMetadata metadata = FileSys::ProgramMetadata::GetDefault();
    g_settings->SetInt(NXCpuSetting::NceMaxSvcId, static_cast<int32_t>(metadata.GetMaxSvcId()));

    IOperatingSystem & operatingSystem = modules.OperatingSystem();

    // Enable direct memory mapping in case of NCE.
    uint64_t fastmem_base = 0;
    if (g_settings->GetBool(NXCpuSetting::NceEnabled))
    {
        IDeviceMemory & buffer = operatingSystem.DeviceMemory();
        buffer.EnableDirectMappedAddress();
        fastmem_base = reinterpret_cast<uint64_t>(buffer.VirtualBasePointer());
#if defined(__APPLE__)
        if (fastmem_base == 0)
        {
            LOG_WARNING(Loader, "NCE address windows unavailable, falling back to Dynarmic before patching");
            g_settings->SetBool(NXCpuSetting::NceEnabled, false);
        }
#endif
    }

#if defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    const Kernel::CodeSet::Segment & code = codeset.CodeSegment();

    IPatchCollectionPtr patch_ctx(modules.Cpu().CreatePatchCollection(true));
    int32_t patch_index = -1;
    if (patch_ctx)
    {
        patch_index = patch_ctx->GetLastIndex();
        patch_ctx->PatchText(patch_index, program_image.data(), image_size, (uint32_t)code.offset, code.size, 0, 0);
        patch_index = patch_ctx->GetLastIndex();
        image_size += patch_ctx->GetTotalPatchSize();
    }
#endif

    uint64_t process_base = 0;
    if (!operatingSystem.SetupCurrentProcess(image_size, metadata, fastmem_base, process_base, processID, false))
    {
        return false;
    }
    baseAddress = process_base;

    // Relocate code patch and copy to the program_image if running under NCE.
    // This needs to be after LoadFromMetadata so we can use the process entry point.
#if defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    if (patch_ctx && patch_index >= 0 && g_settings->GetBool(NXCpuSetting::NceEnabled))
    {
        uint32_t reloc_size = static_cast<uint32_t>(program_image.size());
        program_image.resize(reloc_size + patch_ctx->GetTotalPatchSize());
        uint64_t patch_segment_addr = 0;
        uint32_t patch_segment_size = 0;
        patch_ctx->Relocate(patch_index, baseAddress, program_image.data(), &reloc_size, (uint32_t)code.offset, code.size, &patch_segment_addr, &patch_segment_size);
        program_image.resize(reloc_size);
        if (patch_segment_size != 0)
        {
            Kernel::CodeSet::Segment & patch_segment = codeset.PatchSegment();
            patch_segment.addr = patch_segment_addr;
            patch_segment.size = patch_segment_size;
        }
    }
#endif

    // Load codeset for current process
    if (!operatingSystem.LoadModule(codeset, baseAddress))
    {
        return false;
    }
    return true;
}

bool AppLoader_NRO::LoadNro(Systemloader & loader, ISystemModules & modules, const FileSys::VfsFile & nro_file, uint64_t & baseAddress, uint64_t & processID)
{
    return LoadNroImpl(loader, modules, nro_file.ReadAllBytes(), baseAddress, processID);
}

AppLoader_NRO::LoadResult AppLoader_NRO::Load(Systemloader & loader, ISystemModules & systemModules)
{
    if (is_loaded) {
        return {LoaderResultStatus::ErrorAlreadyLoaded, {}};
    }

    uint64_t processID{};
    uint64_t baseAddress{};
    if (!LoadNro(loader, systemModules, *file, baseAddress, processID)) {
        return {LoaderResultStatus::ErrorLoadingNRO, {}};
    }

    FileSys::VirtualFile romFS;
    if (ReadRomFS(romFS) != LoaderResultStatus::Success) {
        LOG_WARNING(Service_FS, "Unable to read base RomFS");
    }
    uint64_t program_id{};
    ReadProgramId(program_id);
    loader.GetFileSystemController().RegisterProcess(
        processID, program_id,
        std::make_unique<FileSys::RomFSFactory>(romFS, IsRomFSUpdatable(), loader.GetContentProvider(),
                                                loader.GetFileSystemController()));

    is_loaded = true;
    return {LoaderResultStatus::Success, LoadParameters{Kernel::KThread::DefaultThreadPriority,
                                                  Core::Memory::DEFAULT_STACK_SIZE, baseAddress}};
}

LoaderResultStatus AppLoader_NRO::ReadIcon(uint8_t * buffer, uint32_t * bufferSize)
{
    if (icon_data.empty())
    {
        return LoaderResultStatus::ErrorNoIcon;
    }

    if (bufferSize == nullptr)
    {
        return LoaderResultStatus::ErrorNotImplemented;
    }
    if (buffer != nullptr && *bufferSize < (uint32_t)icon_data.size())
    {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    *bufferSize = (uint32_t)icon_data.size();
    if (buffer == nullptr)
    {
        return LoaderResultStatus::Success;
    }
    std::memcpy(buffer, icon_data.data(), icon_data.size());
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NRO::ReadProgramId(uint64_t& out_program_id) {
    if (nacp == nullptr) {
        return LoaderResultStatus::ErrorNoControl;
    }

    out_program_id = nacp->GetTitleId();
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NRO::ReadRomFS(FileSys::VirtualFile& dir) {
    if (romfs == nullptr) {
        return LoaderResultStatus::ErrorNoRomFS;
    }

    dir = romfs;
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NRO::ReadTitle(char * buffer, uint32_t * bufferSize)
{
    if (nacp == nullptr)
    {
        return LoaderResultStatus::ErrorNoControl;
    }
    if (bufferSize == nullptr)
    {
        return LoaderResultStatus::ErrorNotImplemented;
    }
    std::string title = nacp->GetApplicationName();
    if (buffer != nullptr && *bufferSize < (uint32_t)title.size())
    {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    *bufferSize = (uint32_t)title.size();
    if (buffer == nullptr)
    {
        return LoaderResultStatus::Success;
    }
    std::memcpy(buffer, title.data(), title.size());
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NRO::ReadControlData(FileSys::NACP& control) {
    if (nacp == nullptr) {
        return LoaderResultStatus::ErrorNoControl;
    }

    control = *nacp;
    return LoaderResultStatus::Success;
}

bool AppLoader_NRO::IsRomFSUpdatable() const {
    return false;
}

} // namespace Loader
