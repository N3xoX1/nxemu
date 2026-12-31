// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <memory>

#include <array>
#include <cstdint>
#include "common/uuid.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "yuzu_common/fs/fs_util.h"
#include "core/file_sys/save_transaction.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys {

namespace {

bool ShouldSaveDataBeAutomaticallyCreated(SaveDataSpaceId space, const SaveDataAttribute& attr) {
    return attr.type == SaveDataType::Cache || attr.type == SaveDataType::Temporary ||
           (space == SaveDataSpaceId::User && ///< Normal Save Data -- Current Title & User
            (attr.type == SaveDataType::Account || attr.type == SaveDataType::Device) &&
            attr.program_id == 0 && attr.system_save_data_id == 0);
}

std::string GetFutureSaveDataPath(SaveDataSpaceId space_id, SaveDataType type, uint64_t title_id,
                                  UserId user_id) {
    // Only detect nand user saves.
    const auto space_id_path = [space_id]() -> std::string_view {
        switch (space_id) {
        case SaveDataSpaceId::User:
            return "/user/save";
        default:
            return "";
        }
    }();

    if (space_id_path.empty()) {
        return "";
    }

    Common::UUID uuid;
    std::memcpy(uuid.uuid.data(), user_id.data(), sizeof(Common::UUID));

    // Only detect account/device saves from the future location.
    switch (type) {
    case SaveDataType::Account:
        return fmt::format("{}/account/{}/{:016X}/0", space_id_path, uuid.RawString(), title_id);
    case SaveDataType::Device:
        return fmt::format("{}/device/{:016X}/0", space_id_path, title_id);
    default:
        return "";
    }
}

} // Anonymous namespace

SaveDataFactory::SaveDataFactory(ProgramId program_id_, VirtualDir save_directory_) : 
    program_id{program_id_}, 
    dir{std::move(save_directory_)},
    auto_create(true)
{
    // Delete all temporary storages
    // On hardware, it is expected that temporary storage be empty at first use.
    dir->DeleteSubdirectoryRecursive("temp");

    store = SaveStore::Get(Common::FS::ToU8String(dir->GetFullPath()));
    store->Recover();
}

SaveDataFactory::~SaveDataFactory() = default;

VirtualDir SaveDataFactory::Create(SaveDataSpaceId space, const SaveDataAttribute& meta) const
{
    const std::string save_directory = GetFullPath(program_id, dir, space, meta.type, meta.program_id, UserId{meta.user_id[0], meta.user_id[1]}, meta.system_save_data_id, meta.index);
    return dir->CreateDirectoryRelative(save_directory);
}

VirtualDir SaveDataFactory::Open(SaveDataSpaceId space, const SaveDataAttribute& meta) const
{
    const std::string save_directory = GetFullPath(program_id, dir, space, meta.type, meta.program_id, UserId{meta.user_id[0], meta.user_id[1]}, meta.system_save_data_id, meta.index);
    VirtualDir out = dir->GetDirectoryRelative(save_directory);

    if (out == nullptr && (ShouldSaveDataBeAutomaticallyCreated(space, meta) && auto_create))
    {
        out = Create(space, meta);
    }
    // The console drops temporary storage at each start and has no commits for it.
    if (out == nullptr || meta.type == SaveDataType::Temporary)
    {
        return out;
    }
    const std::string save_path = save_directory.substr(save_directory.find_first_not_of('/'));
    {
        std::scoped_lock lock(prepared_mutex);
        if (prepared.insert(save_path).second)
        {
            store->Prepare(save_path);
        }
    }
    return store->Open(save_path, out);
}

VirtualDir SaveDataFactory::GetSaveDataSpaceDirectory(SaveDataSpaceId space) const
{
    return dir->GetDirectoryRelative(GetSaveDataSpaceIdPath(space));
}

std::string SaveDataFactory::GetSaveDataSpaceIdPath(SaveDataSpaceId space)
{
    switch (space)
    {
    case SaveDataSpaceId::System:
        return "/system/";
    case SaveDataSpaceId::User:
    case SaveDataSpaceId::SdUser:
        return "/user/";
    case SaveDataSpaceId::Temporary:
        return "/temp/";
    default:
        ASSERT_MSG(false, "Unrecognized SaveDataSpaceId: {:02X}", static_cast<uint8_t>(space));
        return "/unrecognized/"; ///< To prevent corruption when ignoring asserts.
    }
}

std::string SaveDataFactory::GetFullPath(ProgramId program_id, VirtualDir dir, SaveDataSpaceId space, SaveDataType type, uint64_t title_id, UserId user_id, uint64_t save_id, uint16_t index)
{
    // According to switchbrew, if a save is of type SaveData and the title id field is 0, it should
    // be interpreted as the title id of the current process. Games open their cache storage the
    // same way; without it every game shared one cache folder and read the files of the others.
    if (type == SaveDataType::Account || type == SaveDataType::Device || type == SaveDataType::Cache)
    {
        if (title_id == 0)
        {
            title_id = program_id;
        }
    }

    // For compat with a future impl.
    if (std::string future_path = GetFutureSaveDataPath(space, type, title_id & ~(0xFFULL), user_id); !future_path.empty())
    {
        // Check if this location exists, and prefer it over the old.
        if (const VirtualDir future_dir = dir->GetDirectoryRelative(future_path); future_dir != nullptr)
        {
            LOG_INFO(Service_FS, "Using save at new location: {}", future_path);
            return future_path;
        }
    }

    std::string out = GetSaveDataSpaceIdPath(space);

    switch (type) 
    {
    case SaveDataType::System:
        return fmt::format("{}save/{:016X}/{:016X}{:016X}", out, save_id, user_id[1], user_id[0]);
    case SaveDataType::Account:
    case SaveDataType::Device:
        return fmt::format("{}save/{:016X}/{:016X}{:016X}/{:016X}", out, 0, user_id[1], user_id[0], title_id);
    case SaveDataType::Temporary:
        return fmt::format("{}{:016X}/{:016X}{:016X}/{:016X}", out, 0, user_id[1], user_id[0], title_id);
    case SaveDataType::Cache:
        if (index != 0)
        {
            // A game can have several cache storages. The first one keeps the folder they all shared.
            return fmt::format("{}save/cachestorage/{:016X}/{}", out, title_id, index);
        }
        return fmt::format("{}save/cache/{:016X}", out, title_id);
    default:
        ASSERT_MSG(false, "Unrecognized SaveDataType: {:02X}", static_cast<uint8_t>(type));
        return fmt::format("{}save/unknown_{:X}/{:016X}", out, static_cast<uint8_t>(type), title_id);
    }
}

std::string SaveDataFactory::GetUserGameSaveDataRoot(UserId user_id, bool future)
{
    if (future)
    {
        Common::UUID uuid;
        std::memcpy(uuid.uuid.data(), user_id.data(), sizeof(Common::UUID));
        return fmt::format("/user/save/account/{}", uuid.RawString());
    }
    return fmt::format("/user/save/{:016X}/{:016X}{:016X}", 0, user_id[1], user_id[0]);
}

SaveDataSize SaveDataFactory::ReadSaveDataSize(SaveDataType type, uint64_t title_id, UserId user_id) const
{
    const std::string path = GetFullPath(program_id, dir, SaveDataSpaceId::User, type, title_id, user_id, 0);
    const VirtualDir relative_dir = GetOrCreateDirectoryRelative(dir, path);

    const VirtualFile size_file = relative_dir->GetFile(GetSaveDataSizeFileName());
    if (size_file == nullptr || size_file->GetSize() < sizeof(SaveDataSize))
    {
        return {0, 0};
    }

    SaveDataSize out;
    if (size_file->ReadObject(&out) != sizeof(SaveDataSize))
    {
        return {0, 0};
    }
    return out;
}

void SaveDataFactory::WriteSaveDataSize(SaveDataType type, uint64_t title_id, UserId user_id, SaveDataSize new_value) const
{
    const std::string path = GetFullPath(program_id, dir, SaveDataSpaceId::User, type, title_id, user_id, 0);
    const VirtualDir relative_dir = GetOrCreateDirectoryRelative(dir, path);

    const VirtualFile size_file = relative_dir->CreateFile(GetSaveDataSizeFileName());
    if (size_file == nullptr)
    {
        return;
    }

    size_file->Resize(sizeof(SaveDataSize));
    size_file->WriteObject(new_value);
}

void SaveDataFactory::SetAutoCreate(bool state)
{
    auto_create = state;
}

} // namespace FileSys

SaveDataFactoryImpl::SaveDataFactoryImpl(std::shared_ptr<FileSys::SaveDataFactory> saveDataFactory) :
    m_saveDataFactory(saveDataFactory)
{
}

SaveDataFactoryImpl::~SaveDataFactoryImpl()
{
}

bool SaveDataFactoryImpl::CreateSaveData(IVirtualDirectory ** out_save_data, SaveDataSpaceId space, const SaveDataAttribute & attribute)
{
    FileSys::VirtualDir out_dir = m_saveDataFactory->Create(space, attribute);
    if (out_dir == nullptr)
    {
        return false;
    }
    *out_save_data = std::make_unique<VirtualDirectoryImpl>(out_dir).release();
    return true;
}

bool SaveDataFactoryImpl::OpenSaveData(IVirtualDirectory ** out_save_data, SaveDataSpaceId space, const SaveDataAttribute & attribute)
{
    FileSys::VirtualDir out_dir = m_saveDataFactory->Open(space, attribute);
    if (out_dir == nullptr) 
    {
        return false;
    }
    *out_save_data = std::make_unique<VirtualDirectoryImpl>(out_dir).release();
    return true;
}

void SaveDataFactoryImpl::SetAutoCreate(bool state)
{
    if (m_saveDataFactory)
    {
        m_saveDataFactory->SetAutoCreate(state);
    }
}

void SaveDataFactoryImpl::Release()
{
    delete this;
}
