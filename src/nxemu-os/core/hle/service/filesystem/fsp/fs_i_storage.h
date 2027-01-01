// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/service.h"
#include <yuzu_common/fs/filesystem_interfaces.h>

namespace SaveState {
class Archive;
}

namespace Service::FileSystem {

class IStorage final : public ServiceFramework<IStorage> {
public:
    explicit IStorage(Core::System& system_, IVirtualFilePtr && backend_);

    // It has nothing that changes after it is made.
    void Serialize(SaveState::Archive&) {}

private:
    IVirtualFilePtr backend;
    void ReadWithTiming(HLERequestContext& ctx);

    Result Read(
        OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_bytes,
        int64_t offset, int64_t length);
    Result GetSize(Out<uint64_t> out_size);
};

} // namespace Service::FileSystem
