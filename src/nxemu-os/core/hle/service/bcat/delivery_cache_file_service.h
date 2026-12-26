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

class IDeliveryCacheFileService final : public ServiceFramework<IDeliveryCacheFileService> {
public:
    explicit IDeliveryCacheFileService(Core::System& system_, IVirtualDirectoryPtr root_);
    ~IDeliveryCacheFileService() override;

private:
    Result Open(const DirectoryName& dir_name_raw, const FileName& file_name_raw);
    Result Read(Out<uint64_t> out_buffer_size, uint64_t offset,
                OutBuffer<BufferAttr_HipcMapAlias> out_buffer);
    Result GetSize(Out<uint64_t> out_size);
    Result GetDigest(Out<BcatDigest> out_digest);

    IVirtualDirectoryPtr root;
    IVirtualFilePtr current_file;
};

} // namespace Service::BCAT
