// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cinttypes>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "core/core.h"
#include "core/file_sys/errors.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/result.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"
#include "core/hle/service/filesystem/fsp/fs_i_save_data_info_reader.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/filesystem/fsp/fsp_srv.h"
#include "core/hle/service/filesystem/fsp/fsp_types.h"
#include "core/hle/service/filesystem/fsp/save_data_transfer_prohibiter.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/save_state/archive.h"
#include <cstdint>
#include "common/hex_util.h"
#include "module_common/log.h"
#include "yuzu_common/string_util.h"
#include "common/asserts.h"
#include <nxemu-module-spec/system_loader.h>
#include <yuzu_common/fs/filesystem_interfaces.h>

namespace
{
std::string DebugInfo(const SaveDataAttribute & attr)
{
    return fmt::format("[title_id={:016X}, user_id={:016X}{:016X}, save_id={:016X}, type={:02X}, rank={}, index={}]", attr.program_id, attr.user_id[1], attr.user_id[0], attr.system_save_data_id, static_cast<uint8_t>(attr.type), static_cast<uint8_t>(attr.rank), attr.index);
}
} // namespace

namespace Service::FileSystem
{

FSP_SRV::FSP_SRV(Core::System & system_) :
    ServiceFramework(system_, "fsp-srv"),
    fsc(system_.GetSystemloader().FileSystemController())
{
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, nullptr, "OpenFileSystem"},
        {1, D<&FSP_SRV::SetCurrentProcess>, "SetCurrentProcess"},
        {2, D<&FSP_SRV::OpenDataFileSystemByCurrentProcess>, "OpenDataFileSystemByCurrentProcess"},
        {7, D<&FSP_SRV::OpenFileSystemWithPatch>, "OpenFileSystemWithPatch"},
        {8, nullptr, "OpenFileSystemWithId"},
        {9, nullptr, "OpenDataFileSystemByApplicationId"},
        {11, nullptr, "OpenBisFileSystem"},
        {12, nullptr, "OpenBisStorage"},
        {13, nullptr, "InvalidateBisCache"},
        {17, nullptr, "OpenHostFileSystem"},
        {18, D<&FSP_SRV::OpenSdCardFileSystem>, "OpenSdCardFileSystem"},
        {19, nullptr, "FormatSdCardFileSystem"},
        {21, nullptr, "DeleteSaveDataFileSystem"},
        {22, D<&FSP_SRV::CreateSaveDataFileSystem>, "CreateSaveDataFileSystem"},
        {23, D<&FSP_SRV::CreateSaveDataFileSystemBySystemSaveDataId>, "CreateSaveDataFileSystemBySystemSaveDataId"},
        {24, nullptr, "RegisterSaveDataFileSystemAtomicDeletion"},
        {25, nullptr, "DeleteSaveDataFileSystemBySaveDataSpaceId"},
        {26, nullptr, "FormatSdCardDryRun"},
        {27, D<&FSP_SRV::IsExFatSupported>, "IsExFatSupported"},
        {28, nullptr, "DeleteSaveDataFileSystemBySaveDataAttribute"},
        {30, nullptr, "OpenGameCardStorage"},
        {31, nullptr, "OpenGameCardFileSystem"},
        {32, D<&FSP_SRV::ExtendSaveDataFileSystem>, "ExtendSaveDataFileSystem"},
        {33, nullptr, "DeleteCacheStorage"},
        {34, D<&FSP_SRV::GetCacheStorageSize>, "GetCacheStorageSize"},
        {35, nullptr, "CreateSaveDataFileSystemByHashSalt"},
        {36, nullptr, "OpenHostFileSystemWithOption"},
        {51, D<&FSP_SRV::OpenSaveDataFileSystem>, "OpenSaveDataFileSystem"},
        {52, D<&FSP_SRV::OpenSaveDataFileSystemBySystemSaveDataId>, "OpenSaveDataFileSystemBySystemSaveDataId"},
        {53, D<&FSP_SRV::OpenReadOnlySaveDataFileSystem>, "OpenReadOnlySaveDataFileSystem"},
        {57, D<&FSP_SRV::ReadSaveDataFileSystemExtraDataBySaveDataSpaceId>, "ReadSaveDataFileSystemExtraDataBySaveDataSpaceId"},
        {58, D<&FSP_SRV::ReadSaveDataFileSystemExtraData>, "ReadSaveDataFileSystemExtraData"},
        {59, D<&FSP_SRV::WriteSaveDataFileSystemExtraData>, "WriteSaveDataFileSystemExtraData"},
        {60, nullptr, "OpenSaveDataInfoReader"},
        {61, D<&FSP_SRV::OpenSaveDataInfoReaderBySaveDataSpaceId>, "OpenSaveDataInfoReaderBySaveDataSpaceId"},
        {62, D<&FSP_SRV::OpenSaveDataInfoReaderOnlyCacheStorage>, "OpenSaveDataInfoReaderOnlyCacheStorage"},
        {64, nullptr, "OpenSaveDataInternalStorageFileSystem"},
        {65, nullptr, "UpdateSaveDataMacForDebug"},
        {66, nullptr, "WriteSaveDataFileSystemExtraData2"},
        {67, D<&FSP_SRV::FindSaveDataWithFilter>, "FindSaveDataWithFilter"},
        {68, nullptr, "OpenSaveDataInfoReaderBySaveDataFilter"},
        {69, D<&FSP_SRV::ReadSaveDataFileSystemExtraDataBySaveDataAttribute>, "ReadSaveDataFileSystemExtraDataBySaveDataAttribute"},
        {70, D<&FSP_SRV::WriteSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute>, "WriteSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute"},
        {71, D<&FSP_SRV::ReadSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute>, "ReadSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute"},
        {80, nullptr, "OpenSaveDataMetaFile"},
        {81, nullptr, "OpenSaveDataTransferManager"},
        {82, nullptr, "OpenSaveDataTransferManagerVersion2"},
        {83, D<&FSP_SRV::OpenSaveDataTransferProhibiter>, "OpenSaveDataTransferProhibiter"},
        {84, nullptr, "ListApplicationAccessibleSaveDataOwnerId"},
        {85, nullptr, "OpenSaveDataTransferManagerForSaveDataRepair"},
        {86, nullptr, "OpenSaveDataMover"},
        {87, nullptr, "OpenSaveDataTransferManagerForRepair"},
        {100, nullptr, "OpenImageDirectoryFileSystem"},
        {101, nullptr, "OpenBaseFileSystem"},
        {102, nullptr, "FormatBaseFileSystem"},
        {110, nullptr, "OpenContentStorageFileSystem"},
        {120, nullptr, "OpenCloudBackupWorkStorageFileSystem"},
        {130, nullptr, "OpenCustomStorageFileSystem"},
        {200, D<&FSP_SRV::OpenDataStorageByCurrentProcess>, "OpenDataStorageByCurrentProcess"},
        {201, nullptr, "OpenDataStorageByProgramId"},
        {202, D<&FSP_SRV::OpenDataStorageByDataId>, "OpenDataStorageByDataId"},
        {203, D<&FSP_SRV::OpenPatchDataStorageByCurrentProcess>, "OpenPatchDataStorageByCurrentProcess"},
        {204, nullptr, "OpenDataFileSystemByProgramIndex"},
        {205, D<&FSP_SRV::OpenDataStorageWithProgramIndex>, "OpenDataStorageWithProgramIndex"},
        {206, nullptr, "OpenDataStorageByPath"},
        {210, D<&FSP_SRV::SetCurrentProcess>, "SetCurrentProcess"},
        {400, nullptr, "OpenDeviceOperator"},
        {500, nullptr, "OpenSdCardDetectionEventNotifier"},
        {501, nullptr, "OpenGameCardDetectionEventNotifier"},
        {510, nullptr, "OpenSystemDataUpdateEventNotifier"},
        {511, nullptr, "NotifySystemDataUpdateEvent"},
        {520, nullptr, "SimulateGameCardDetectionEvent"},
        {600, nullptr, "SetCurrentPosixTime"},
        {601, nullptr, "QuerySaveDataTotalSize"},
        {602, nullptr, "VerifySaveDataFileSystem"},
        {603, nullptr, "CorruptSaveDataFileSystem"},
        {604, nullptr, "CreatePaddingFile"},
        {605, nullptr, "DeleteAllPaddingFiles"},
        {606, nullptr, "GetRightsId"},
        {607, nullptr, "RegisterExternalKey"},
        {608, nullptr, "UnregisterAllExternalKey"},
        {609, nullptr, "GetRightsIdByPath"},
        {610, nullptr, "GetRightsIdAndKeyGenerationByPath"},
        {611, nullptr, "SetCurrentPosixTimeWithTimeDifference"},
        {612, nullptr, "GetFreeSpaceSizeForSaveData"},
        {613, nullptr, "VerifySaveDataFileSystemBySaveDataSpaceId"},
        {614, nullptr, "CorruptSaveDataFileSystemBySaveDataSpaceId"},
        {615, nullptr, "QuerySaveDataInternalStorageTotalSize"},
        {616, nullptr, "GetSaveDataCommitId"},
        {617, nullptr, "UnregisterExternalKey"},
        {620, nullptr, "SetSdCardEncryptionSeed"},
        {630, nullptr, "SetSdCardAccessibility"},
        {631, nullptr, "IsSdCardAccessible"},
        {640, nullptr, "IsSignedSystemPartitionOnSdCardValid"},
        {700, nullptr, "OpenAccessFailureResolver"},
        {701, nullptr, "GetAccessFailureDetectionEvent"},
        {702, nullptr, "IsAccessFailureDetected"},
        {710, nullptr, "ResolveAccessFailure"},
        {720, nullptr, "AbandonAccessFailure"},
        {800, nullptr, "GetAndClearFileSystemProxyErrorInfo"},
        {810, nullptr, "RegisterProgramIndexMapInfo"},
        {1000, nullptr, "SetBisRootForHost"},
        {1001, nullptr, "SetSaveDataSize"},
        {1002, nullptr, "SetSaveDataRootPath"},
        {1003, D<&FSP_SRV::DisableAutoSaveDataCreation>, "DisableAutoSaveDataCreation"},
        {1004, D<&FSP_SRV::SetGlobalAccessLogMode>, "SetGlobalAccessLogMode"},
        {1005, D<&FSP_SRV::GetGlobalAccessLogMode>, "GetGlobalAccessLogMode"},
        {1006, D<&FSP_SRV::OutputAccessLogToSdCard>, "OutputAccessLogToSdCard"},
        {1007, nullptr, "RegisterUpdatePartition"},
        {1008, nullptr, "OpenRegisteredUpdatePartition"},
        {1009, nullptr, "GetAndClearMemoryReportInfo"},
        {1010, nullptr, "SetDataStorageRedirectTarget"},
        {1011, D<&FSP_SRV::GetProgramIndexForAccessLog>, "GetProgramIndexForAccessLog"},
        {1012, nullptr, "GetFsStackUsage"},
        {1013, nullptr, "UnsetSaveDataRootPath"},
        {1014, nullptr, "OutputMultiProgramTagAccessLog"},
        {1016, D<&FSP_SRV::FlushAccessLogOnSdCard>, "FlushAccessLogOnSdCard"},
        {1017, nullptr, "OutputApplicationInfoAccessLog"},
        {1018, nullptr, "SetDebugOption"},
        {1019, nullptr, "UnsetDebugOption"},
        {1100, nullptr, "OverrideSaveDataTransferTokenSignVerificationKey"},
        {1110, nullptr, "CorruptSaveDataFileSystemBySaveDataSpaceId2"},
        {1200, D<&FSP_SRV::OpenMultiCommitManager>, "OpenMultiCommitManager"},
        {1300, nullptr, "OpenBisWiper"},
    };
    // clang-format on
    RegisterHandlers(functions);
}

FSP_SRV::~FSP_SRV() = default;

Result FSP_SRV::SetCurrentProcess(ClientProcessId pid)
{
    LOG_DEBUG(Service_FS, "called. current_process_id=0x{:016X}", *pid);
    R_RETURN(BindProcess(*pid));
}

Result FSP_SRV::BindProcess(uint64_t next_process_id)
{
    uint64_t next_program_id{};
    SaveDataFactoryPtr next_save_data_controller;
    RomFsControllerPtr next_romfs_controller;
    if (!fsc.OpenProcess(&next_program_id, next_save_data_controller.GetAddressForSet(),
                         next_romfs_controller.GetAddressForSet(), next_process_id))
    {
        return FileSys::ResultTargetNotFound;
    }

    // Command 210 can bind this session again. Do not retain another process's RomFS.
    if (current_process_id != next_process_id || program_id != next_program_id)
    {
        romfs = IVirtualFilePtr{};
    }
    current_process_id = next_process_id;
    program_id = next_program_id;
    save_data_controller = std::move(next_save_data_controller);
    romfs_controller = std::move(next_romfs_controller);
    R_SUCCEED();
}

Result FSP_SRV::EnsureProcess()
{
    // A save state sends the requests that opened something again, but not those that only set something.
    if (romfs_controller && save_data_controller)
    {
        R_SUCCEED();
    }
    Kernel::KProcess * const process = system.ApplicationProcess();
    R_UNLESS(process != nullptr, FileSys::ResultTargetNotFound);
    R_TRY(BindProcess(process->GetProcessId()));
    R_UNLESS(romfs_controller && save_data_controller, FileSys::ResultTargetNotFound);
    R_SUCCEED();
}

Result FSP_SRV::OpenFileSystemWithPatch(OutInterface<IFileSystem> out_interface, FileSystemProxyType type, uint64_t open_program_id)
{
    LOG_DEBUG(Service_FS, "called with type={}, program_id={:016X}", type, open_program_id);

    R_UNLESS(type == FileSystemProxyType::Manual, FileSys::ResultTargetNotFound);

    R_TRY(EnsureProcess());
    IVirtualFilePtr manual_romfs(romfs_controller->OpenRomFS(open_program_id, StorageId::None, LoaderContentRecordType::HtmlDocument));

    IVirtualFilePtr patched_romfs;
    if (manual_romfs)
    {
        patched_romfs = IVirtualFilePtr(romfs_controller->PatchBaseNca(open_program_id, StorageId::None, LoaderContentRecordType::HtmlDocument, *manual_romfs));
    }
    else
    {
        IRomInfoPtr loaded_rom(system.GetSystemloader().LoadedRomInfo());
        if (loaded_rom)
        {
            patched_romfs = IVirtualFilePtr(loaded_rom->ReadManualRomFS());
        }
    }
    R_UNLESS(patched_romfs, FileSys::ResultTargetNotFound);

    IVirtualDirectoryPtr extracted_romfs(patched_romfs->ExtractRomFS());
    R_UNLESS(extracted_romfs, FileSys::ResultTargetNotFound);

    *out_interface = std::make_shared<IFileSystem>(system, std::move(extracted_romfs), SizeGetter::FromStorageId(fsc, StorageId::NandUser));
    R_SUCCEED();
}

Result FSP_SRV::OpenSdCardFileSystem(OutInterface<IFileSystem> out_interface)
{
    LOG_DEBUG(Service_FS, "called");

    IVirtualDirectoryPtr sdmc_dir;
    if (!fsc.OpenSDMC(sdmc_dir.GetAddressForSet()))
    {
        R_RETURN(FileSys::ResultPortSdCardNoDevice);
    }
    *out_interface = std::make_shared<IFileSystem>(system, std::move(sdmc_dir), SizeGetter::FromStorageId(fsc, StorageId::SdCard));
    R_SUCCEED();
}

Result FSP_SRV::CreateSaveDataFileSystem(CreateSaveDataFileSystemRequest request)
{
    LOG_DEBUG(Service_FS, "called save_struct = {}", DebugInfo(request.attribute));

    IVirtualDirectoryPtr save_data_dir;
    R_TRY(EnsureProcess());
    R_RETURN(save_data_controller->CreateSaveData(save_data_dir.GetAddressForSet(), request.creation_info.space_id, request.attribute) ? ResultSuccess : FileSys::ResultTargetNotFound);
}

Result FSP_SRV::CreateSaveDataFileSystemBySystemSaveDataId(SaveDataAttribute save_struct, FileSys::SaveDataCreationInfo save_create_struct)
{
    LOG_DEBUG(Service_FS, "called save_struct = {}", DebugInfo(save_struct));

    IVirtualDirectoryPtr save_data_dir;
    R_TRY(EnsureProcess());
    R_RETURN(save_data_controller->CreateSaveData(save_data_dir.GetAddressForSet(), SaveDataSpaceId::System, save_struct) ? ResultSuccess : FileSys::ResultTargetNotFound);
}

Result FSP_SRV::IsExFatSupported(Out<bool> out_is_supported)
{
    LOG_WARNING(Service_FS, "(STUBBED) called");

    *out_is_supported = true;

    R_SUCCEED();
}

Result FSP_SRV::OpenSaveDataFileSystem(OutInterface<IFileSystem> out_interface, SaveDataSpaceId space_id, SaveDataAttribute attribute)
{
    LOG_INFO(Service_FS, "called.");

    IVirtualDirectoryPtr dir;
    R_TRY(EnsureProcess());
    R_TRY(save_data_controller->OpenSaveData(dir.GetAddressForSet(), space_id, attribute) ? ResultSuccess : FileSys::ResultTargetNotFound);

    StorageId id{};
    switch (space_id)
    {
    case SaveDataSpaceId::User:
        id = StorageId::NandUser;
        break;
    case SaveDataSpaceId::SdSystem:
    case SaveDataSpaceId::SdUser:
        id = StorageId::SdCard;
        break;
    case SaveDataSpaceId::System:
        id = StorageId::NandSystem;
        break;
    // Temporary/ProperSystem/SafeMode aren't backed by separate storage yet;
    // pick the closest underlying StorageId so SizeGetter::FromStorageId returns sane values.
    case SaveDataSpaceId::Temporary:
        id = StorageId::NandUser;
        break;
    case SaveDataSpaceId::ProperSystem:
    case SaveDataSpaceId::SafeMode:
        id = StorageId::NandSystem;
        break;
    }

    *out_interface = std::make_shared<IFileSystem>(system, std::move(dir), SizeGetter::FromStorageId(fsc, id));
    R_SUCCEED();
}

Result FSP_SRV::OpenSaveDataFileSystemBySystemSaveDataId(OutInterface<IFileSystem> out_interface, SaveDataSpaceId space_id, SaveDataAttribute attribute)
{
    LOG_WARNING(Service_FS, "(STUBBED) called, delegating to 51 OpenSaveDataFilesystem");
    R_RETURN(OpenSaveDataFileSystem(out_interface, space_id, attribute));
}

Result FSP_SRV::OpenReadOnlySaveDataFileSystem(OutInterface<IFileSystem> out_interface, SaveDataSpaceId space_id, SaveDataAttribute attribute)
{
    LOG_WARNING(Service_FS, "(STUBBED) called, delegating to 51 OpenSaveDataFilesystem");
    R_RETURN(OpenSaveDataFileSystem(out_interface, space_id, attribute));
}

Result FSP_SRV::OpenSaveDataInfoReaderBySaveDataSpaceId(OutInterface<ISaveDataInfoReader> out_interface, SaveDataSpaceId space)
{
    LOG_WARNING(Service_FS, "(STUBBED) called, space={}", space);

    *out_interface = std::make_shared<ISaveDataInfoReader>(system);
    R_SUCCEED();
}

Result FSP_SRV::OpenSaveDataInfoReaderOnlyCacheStorage(OutInterface<ISaveDataInfoReader> out_interface)
{
    LOG_WARNING(Service_FS, "(STUBBED) called");

    *out_interface = std::make_shared<ISaveDataInfoReader>(system);
    R_SUCCEED();
}

Result FSP_SRV::FindSaveDataWithFilter(Out<int64_t> out_count, OutBuffer<BufferAttr_HipcMapAlias> out_buffer, SaveDataSpaceId space_id, FileSys::SaveDataFilter filter)
{
    LOG_WARNING(Service_FS, "(STUBBED) called");
    R_THROW(FileSys::ResultTargetNotFound);
}

Result FSP_SRV::WriteSaveDataFileSystemExtraData(InBuffer<BufferAttr_HipcMapAlias> buffer, SaveDataSpaceId space_id, uint64_t save_data_id)
{
    LOG_WARNING(Service_FS, "(STUBBED) called, space_id={}, save_data_id={:016X}", space_id, save_data_id);
    R_SUCCEED();
}

Result FSP_SRV::WriteSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute(InBuffer<BufferAttr_HipcMapAlias> buffer, InBuffer<BufferAttr_HipcMapAlias> mask_buffer, SaveDataSpaceId space_id, SaveDataAttribute attribute)
{
    LOG_WARNING(Service_FS, "(STUBBED) called, space_id={}, attribute.program_id={:016X}\nattribute.user_id={:016X}{:016X}, attribute.save_id={:016X}\nattribute.type={}, attribute.rank={}, attribute.index={}", space_id, attribute.program_id, attribute.user_id[1], attribute.user_id[0], attribute.system_save_data_id, attribute.type, attribute.rank, attribute.index);
    R_SUCCEED();
}

Result FSP_SRV::ReadSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute(SaveDataSpaceId space_id, SaveDataAttribute attribute, InBuffer<BufferAttr_HipcMapAlias> mask_buffer, OutBuffer<BufferAttr_HipcMapAlias> out_buffer)
{
    // Stub this to None for now, backend needs an impl to read/write the SaveDataExtraData
    // In an earlier version of the code, this was returned as an out argument, but this is not
    // correct
    [[maybe_unused]] constexpr uint32_t flags = static_cast<uint32_t>(FileSys::SaveDataFlags::None);

    LOG_WARNING(Service_FS, "(STUBBED) called, flags={}, space_id={}, attribute.program_id={:016X}\nattribute.user_id={:016X}{:016X}, attribute.save_id={:016X}\nattribute.type={}, attribute.rank={}, attribute.index={}", flags, space_id, attribute.program_id, attribute.user_id[1], attribute.user_id[0], attribute.system_save_data_id, attribute.type, attribute.rank, attribute.index);
    R_SUCCEED();
}

Result FSP_SRV::ReadSaveDataFileSystemExtraData(OutBuffer<BufferAttr_HipcMapAlias> out_buffer, uint64_t save_data_id)
{
    // Stub, backend needs an impl to read/write the SaveDataExtraData
    LOG_WARNING(Service_FS, "(STUBBED) called, save_data_id={:016X}", save_data_id);
    std::memset(out_buffer.data(), 0, out_buffer.size());
    R_SUCCEED();
}

Result FSP_SRV::ReadSaveDataFileSystemExtraDataBySaveDataAttribute(OutBuffer<BufferAttr_HipcMapAlias> out_buffer, SaveDataSpaceId space_id, SaveDataAttribute attribute)
{
    // Stub, backend needs an impl to read/write the SaveDataExtraData
    LOG_WARNING(Service_FS, "(STUBBED) called, space_id={}, attribute.program_id={:016X}\nattribute.user_id={:016X}{:016X}, attribute.save_id={:016X}\nattribute.type={}, attribute.rank={}, attribute.index={}", space_id, attribute.program_id, attribute.user_id[1], attribute.user_id[0], attribute.system_save_data_id, attribute.type, attribute.rank, attribute.index);
    std::memset(out_buffer.data(), 0, out_buffer.size());
    R_SUCCEED();
}

Result FSP_SRV::ReadSaveDataFileSystemExtraDataBySaveDataSpaceId(OutBuffer<BufferAttr_HipcMapAlias> out_buffer, SaveDataSpaceId space_id, uint64_t save_data_id)
{
    // Stub, backend needs an impl to read/write the SaveDataExtraData
    LOG_WARNING(Service_FS, "(STUBBED) called, space_id={}, save_data_id={:016X}", space_id, save_data_id);
    std::memset(out_buffer.data(), 0, out_buffer.size());
    R_SUCCEED();
}

Result FSP_SRV::OpenSaveDataTransferProhibiter(OutInterface<ISaveDataTransferProhibiter> out_prohibiter, uint64_t id)
{
    LOG_WARNING(Service_FS, "(STUBBED) called, id={:016X}", id);
    *out_prohibiter = std::make_shared<ISaveDataTransferProhibiter>(system);
    R_SUCCEED();
}

// Firmware 23 compatibility, adapted from Eden PR #4390 for the NXEmu loader ABI.
Result FSP_SRV::OpenDataFileSystemByCurrentProcess(OutInterface<IFileSystem> out_interface)
{
    LOG_DEBUG(Service_FS, "called");

    if (!romfs)
    {
        R_TRY(EnsureProcess());
        IVirtualFilePtr current_romfs(romfs_controller->OpenRomFSCurrentProcess());
        R_UNLESS(current_romfs, FileSys::ResultTargetNotFound);
        romfs = std::move(current_romfs);
    }

    IVirtualDirectoryPtr extracted_romfs(romfs->ExtractRomFS());
    R_UNLESS(extracted_romfs, FileSys::ResultTargetNotFound);
    *out_interface = std::make_shared<IFileSystem>(system, std::move(extracted_romfs),
                                                   SizeGetter::FromStorageId(fsc, StorageId::NandUser));
    R_SUCCEED();
}

Result FSP_SRV::OpenDataStorageByCurrentProcess(OutInterface<IStorage> out_interface)
{
    LOG_DEBUG(Service_FS, "called");

    if (!romfs)
    {
        R_TRY(EnsureProcess());
        IVirtualFilePtr current_romfs(romfs_controller->OpenRomFSCurrentProcess());
        if (!current_romfs)
        {
            // TODO (bunnei): Find the right error code to use here
            LOG_CRITICAL(Service_FS, "No file system interface available!");
            R_RETURN(ResultUnknown);
        }
        romfs = std::move(current_romfs);
    }
    *out_interface = std::make_shared<IStorage>(system, IVirtualFilePtr(romfs->Duplicate()));
    R_SUCCEED();
}

Result FSP_SRV::OpenDataStorageByDataId(OutInterface<IStorage> out_interface, StorageId storage_id, uint32_t unknown, uint64_t title_id)
{
    LOG_DEBUG(Service_FS, "called with storage_id={:02X}, unknown={:08X}, title_id={:016X}", storage_id, unknown, title_id);
    R_TRY(EnsureProcess());
    IVirtualFilePtr data(romfs_controller->OpenRomFS(title_id, storage_id, LoaderContentRecordType::Data));
    if (!data)
    {
        ISystemloader & loader = system.GetSystemloader();
        IVirtualFile * archive = loader.SynthesizeSystemArchive(title_id);
        if (archive != nullptr)
        {
            *out_interface = std::make_shared<IStorage>(system, IVirtualFilePtr(archive));
            R_SUCCEED();
        }
        LOG_ERROR(Service_FS, "Could not open data storage with title_id={:016X}, storage_id={:02X}", title_id, storage_id);
        R_RETURN(ResultUnknown);
    }
    IVirtualFilePtr patched_file(romfs_controller->PatchBaseNca(title_id, storage_id, LoaderContentRecordType::Data, *data));
    auto storage = std::make_shared<IStorage>(system, std::move(patched_file));
    *out_interface = std::move(storage);
    R_SUCCEED();
}

Result FSP_SRV::OpenPatchDataStorageByCurrentProcess(OutInterface<IStorage> out_interface, StorageId storage_id, uint64_t title_id)
{
    LOG_WARNING(Service_FS, "(STUBBED) called with storage_id={:02X}, title_id={:016X}", storage_id, title_id);
    R_RETURN(FileSys::ResultTargetNotFound);
}

Result FSP_SRV::OpenDataStorageWithProgramIndex(OutInterface<IStorage> out_interface, uint8_t program_index)
{
    LOG_DEBUG(Service_FS, "called, program_index={}", program_index);

    // This also sets program_id.
    R_TRY(EnsureProcess());
    constexpr uint64_t BaseTitleIdMask = 0xFFFFFFFFFFFFE000ULL;
    const uint64_t target_program_id = (program_id & BaseTitleIdMask) + program_index;

    IVirtualFilePtr base_romfs(romfs_controller->OpenRomFS(target_program_id, StorageId::None, LoaderContentRecordType::Program));
    if (!base_romfs)
    {
        LOG_ERROR(Service_FS, "Could not open storage with program_index={}", program_index);
        R_RETURN(ResultUnknown);
    }

    IVirtualFilePtr patched_romfs(romfs_controller->PatchBaseNca(target_program_id, StorageId::None, LoaderContentRecordType::Program, *base_romfs));
    if (!patched_romfs)
    {
        LOG_ERROR(Service_FS, "Could not patch storage with program_index={}", program_index);
        R_RETURN(ResultUnknown);
    }

    *out_interface = std::make_shared<IStorage>(system, std::move(patched_romfs));
    R_SUCCEED();
}

Result FSP_SRV::DisableAutoSaveDataCreation()
{
    LOG_DEBUG(Service_FS, "called");
    R_TRY(EnsureProcess());
    save_data_controller->SetAutoCreate(false);
    R_SUCCEED();
}

Result FSP_SRV::SetGlobalAccessLogMode(AccessLogMode access_log_mode_)
{
    LOG_DEBUG(Service_FS, "called, access_log_mode={}", access_log_mode_);
    access_log_mode = access_log_mode_;
    R_SUCCEED();
}

Result FSP_SRV::GetGlobalAccessLogMode(Out<AccessLogMode> out_access_log_mode)
{
    LOG_DEBUG(Service_FS, "called");
    *out_access_log_mode = access_log_mode;
    R_SUCCEED();
}

Result FSP_SRV::OutputAccessLogToSdCard(InBuffer<BufferAttr_HipcMapAlias> log_message_buffer)
{
    LOG_DEBUG(Service_FS, "called");
    R_SUCCEED();
}

Result FSP_SRV::GetProgramIndexForAccessLog(Out<AccessLogVersion> out_access_log_version, Out<uint32_t> out_access_log_program_index)
{
    LOG_DEBUG(Service_FS, "(STUBBED) called");

    *out_access_log_version = AccessLogVersion::Latest;
    *out_access_log_program_index = access_log_program_index;

    R_SUCCEED();
}

Result FSP_SRV::FlushAccessLogOnSdCard()
{
    LOG_DEBUG(Service_FS, "(STUBBED) called");
    R_SUCCEED();
}

Result FSP_SRV::ExtendSaveDataFileSystem(SaveDataSpaceId space_id, uint64_t save_data_id, int64_t available_size, int64_t journal_size)
{
    // We don't have an index of save data ids, so we can't implement this.
    LOG_WARNING(Service_FS, "(STUBBED) called, space_id={}, save_data_id={:016X}, available_size={:#x}, journal_size={:#x}", space_id, save_data_id, available_size, journal_size);
    R_SUCCEED();
}

Result FSP_SRV::GetCacheStorageSize(int32_t index, Out<int64_t> out_data_size, Out<int64_t> out_journal_size)
{
    LOG_WARNING(Service_FS, "(STUBBED) called with index={}", index);

    *out_data_size = 0;
    *out_journal_size = 0;

    R_SUCCEED();
}

Result FSP_SRV::OpenMultiCommitManager(OutInterface<IMultiCommitManager> out_interface)
{
    LOG_DEBUG(Service_FS, "called");
    *out_interface = std::make_shared<IMultiCommitManager>(system);
    R_SUCCEED();
}

void FSP_SRV::Serialize(SaveState::Archive& ar) {
    ar(current_process_id, access_log_program_index, access_log_mode, program_id);
    if (ar.IsLoading() && current_process_id != 0 &&
        !fsc.OpenProcess(&program_id, save_data_controller.GetAddressForSet(),
                         romfs_controller.GetAddressForSet(), current_process_id))
    {
        throw Common::StateError("The files of the game cannot be opened");
    }
}

} // namespace Service::FileSystem