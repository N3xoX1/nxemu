// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/fsp/fsp_types.h"
#include "core/hle/service/service.h"
#include "core/file_sys/fs_save_data_types.h"
#include <nxemu-module-spec/system_loader.h>
#include <yuzu_common/fs/filesystem_interfaces.h>

namespace SaveState {
class Archive;
}

namespace FileSys {
class ContentProvider;
class FileSystemBackend;
} // namespace FileSys

namespace Service::FileSystem {

class RomFsController;
class SaveDataController;

class IFileSystem;
class ISaveDataInfoReader;
class ISaveDataTransferProhibiter;
class IStorage;
class IMultiCommitManager;

enum class AccessLogVersion : uint32_t {
    V7_0_0 = 2,

    Latest = V7_0_0,
};

enum class AccessLogMode : uint32_t {
    None,
    Log,
    SdCard,
};

struct CreateSaveDataFileSystemRequest {
    SaveDataAttribute attribute;
    FileSys::SaveDataCreationInfo creation_info;
    FileSys::SaveDataMetaInfo meta_info;
};
static_assert(sizeof(CreateSaveDataFileSystemRequest) == 0x90);

class FSP_SRV final : public ServiceFramework<FSP_SRV> {
public:
    explicit FSP_SRV(Core::System & system_);
    ~FSP_SRV() override;

    void Serialize(SaveState::Archive& ar);

private:
    Result SetCurrentProcess(ClientProcessId pid);
    Result OpenDataFileSystemByCurrentProcess(OutInterface<IFileSystem> out_interface);
    Result OpenFileSystemWithPatch(OutInterface<IFileSystem> out_interface, FileSystemProxyType type, uint64_t open_program_id);
    Result OpenSdCardFileSystem(OutInterface<IFileSystem> out_interface);
    Result IsExFatSupported(Out<bool> out_is_supported);
    Result CreateSaveDataFileSystem(CreateSaveDataFileSystemRequest request);
    Result CreateSaveDataFileSystemBySystemSaveDataId(SaveDataAttribute save_struct, FileSys::SaveDataCreationInfo save_create_struct);
    Result OpenSaveDataFileSystem(OutInterface<IFileSystem> out_interface, SaveDataSpaceId space_id, SaveDataAttribute attribute);
    Result OpenSaveDataFileSystemBySystemSaveDataId(OutInterface<IFileSystem> out_interface, SaveDataSpaceId space_id, SaveDataAttribute attribute);
    Result OpenReadOnlySaveDataFileSystem(OutInterface<IFileSystem> out_interface, SaveDataSpaceId space_id, SaveDataAttribute attribute);
    Result OpenSaveDataInfoReaderBySaveDataSpaceId(OutInterface<ISaveDataInfoReader> out_interface, SaveDataSpaceId space);
    Result OpenSaveDataInfoReaderOnlyCacheStorage(OutInterface<ISaveDataInfoReader> out_interface);
    Result FindSaveDataWithFilter(Out<int64_t> out_count, OutBuffer<BufferAttr_HipcMapAlias> out_buffer, SaveDataSpaceId space_id, FileSys::SaveDataFilter filter);
    Result WriteSaveDataFileSystemExtraData(InBuffer<BufferAttr_HipcMapAlias> buffer, SaveDataSpaceId space_id, uint64_t save_data_id);
    Result WriteSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute(InBuffer<BufferAttr_HipcMapAlias> buffer, InBuffer<BufferAttr_HipcMapAlias> mask_buffer, SaveDataSpaceId space_id, SaveDataAttribute attribute);
    Result ReadSaveDataFileSystemExtraData(OutBuffer<BufferAttr_HipcMapAlias> out_buffer, uint64_t save_data_id);
    Result ReadSaveDataFileSystemExtraDataBySaveDataAttribute(OutBuffer<BufferAttr_HipcMapAlias> out_buffer, SaveDataSpaceId space_id, SaveDataAttribute attribute);
    Result ReadSaveDataFileSystemExtraDataBySaveDataSpaceId(OutBuffer<BufferAttr_HipcMapAlias> out_buffer, SaveDataSpaceId space_id, uint64_t save_data_id);
    Result ReadSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute(SaveDataSpaceId space_id, SaveDataAttribute attribute, InBuffer<BufferAttr_HipcMapAlias> mask_buffer, OutBuffer<BufferAttr_HipcMapAlias> out_buffer);
    Result OpenSaveDataTransferProhibiter(OutInterface<ISaveDataTransferProhibiter> out_prohibiter, uint64_t id);
    Result OpenDataStorageByCurrentProcess(OutInterface<IStorage> out_interface);
    Result OpenDataStorageByDataId(OutInterface<IStorage> out_interface, StorageId storage_id, uint32_t unknown, uint64_t title_id);
    Result OpenPatchDataStorageByCurrentProcess(OutInterface<IStorage> out_interface, StorageId storage_id, uint64_t title_id);
    Result OpenDataStorageWithProgramIndex(OutInterface<IStorage> out_interface, uint8_t program_index);
    Result DisableAutoSaveDataCreation();
    Result SetGlobalAccessLogMode(AccessLogMode access_log_mode_);
    Result GetGlobalAccessLogMode(Out<AccessLogMode> out_access_log_mode);
    Result OutputAccessLogToSdCard(InBuffer<BufferAttr_HipcMapAlias> log_message_buffer);
    Result FlushAccessLogOnSdCard();
    Result GetProgramIndexForAccessLog(Out<AccessLogVersion> out_access_log_version, Out<uint32_t> out_access_log_program_index);
    Result OpenMultiCommitManager(OutInterface<IMultiCommitManager> out_interface);
    Result ExtendSaveDataFileSystem(SaveDataSpaceId space_id, uint64_t save_data_id, int64_t available_size, int64_t journal_size);
    Result GetCacheStorageSize(int32_t index, Out<int64_t> out_data_size, Out<int64_t> out_journal_size);

    Result BindProcess(uint64_t next_process_id);
    Result EnsureProcess();

    IFileSystemController & fsc;
    IVirtualFilePtr romfs;
    uint64_t current_process_id = 0;
    uint32_t access_log_program_index = 0;
    AccessLogMode access_log_mode = AccessLogMode::None;
    uint64_t program_id = 0;
    SaveDataFactoryPtr save_data_controller;
    RomFsControllerPtr romfs_controller;
};

} // namespace Service::FileSystem
