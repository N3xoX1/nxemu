// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include <array>
#include <cstdint>
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"
#include "core/file_sys/fs_save_data_types.h"

namespace SaveState {
class Archive;
}

namespace Service::FileSystem {

class ISaveDataInfoReader final : public ServiceFramework<ISaveDataInfoReader> {
public:
    explicit ISaveDataInfoReader(Core::System& system_);
    ~ISaveDataInfoReader() override;

    struct SaveDataInfo {
        u64_le save_id_unknown;
        SaveDataSpaceId space;
        SaveDataType type;
        INSERT_PADDING_BYTES(0x6);
        std::array<uint8_t, 0x10> user_id;
        u64_le save_id;
        u64_le title_id;
        u64_le save_image_size;
        u16_le index;
        SaveDataRank rank;
        INSERT_PADDING_BYTES(0x25);
    };
    static_assert(sizeof(SaveDataInfo) == 0x60, "SaveDataInfo has incorrect size.");

    Result ReadSaveDataInfo(Out<uint64_t> out_count,
                            OutArray<SaveDataInfo, BufferAttr_HipcMapAlias> out_entries);

    void Serialize(SaveState::Archive& ar);

private:
    std::vector<SaveDataInfo> info;
    uint64_t next_entry_index = 0;
};

} // namespace Service::FileSystem
