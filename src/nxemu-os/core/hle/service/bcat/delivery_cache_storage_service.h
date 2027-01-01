// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/hle/service/bcat/bcat_types.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"
#include "yuzu_common/fs/filesystem_interfaces.h"

namespace Core {
class System;
}

namespace Service::BCAT {
class IDeliveryCacheFileService;
class IDeliveryCacheDirectoryService;

class IDeliveryCacheStorageService final :
    public ServiceFramework<IDeliveryCacheStorageService>
{
public:
    explicit IDeliveryCacheStorageService(Core::System& system_, IVirtualDirectoryPtr root_);
    ~IDeliveryCacheStorageService() override;

    void Serialize(SaveState::Archive& ar);

private:
    Result CreateFileService(OutInterface<IDeliveryCacheFileService> out_interface);
    Result CreateDirectoryService(OutInterface<IDeliveryCacheDirectoryService> out_interface);
    Result EnumerateDeliveryCacheDirectory(Out<int32_t> out_directory_count, OutArray<DirectoryName, BufferAttr_HipcMapAlias> out_directories);

    IVirtualDirectoryPtr root;
    std::vector<DirectoryName> entries;
    std::size_t next_read_index = 0;
};

} // namespace Service::BCAT
