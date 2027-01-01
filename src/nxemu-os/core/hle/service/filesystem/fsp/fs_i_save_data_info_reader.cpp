// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_save_data_info_reader.h"
#include "core/save_state/archive.h"
#include "module_common/log.h"

namespace Service::FileSystem {

ISaveDataInfoReader::ISaveDataInfoReader(Core::System& system_)
    : ServiceFramework{system_, "ISaveDataInfoReader"} {
    static const FunctionInfo functions[] = {
        {0, D<&ISaveDataInfoReader::ReadSaveDataInfo>, "ReadSaveDataInfo"},
    };
    RegisterHandlers(functions);
}

ISaveDataInfoReader::~ISaveDataInfoReader() = default;

// Returns an empty iterator. nxemu does not currently enumerate save data;
// callers receive out_count = 0, which is a legal end-of-iteration response.
Result ISaveDataInfoReader::ReadSaveDataInfo(
    Out<uint64_t> out_count, OutArray<SaveDataInfo, BufferAttr_HipcMapAlias> out_entries) {
    LOG_DEBUG(Service_FS, "called");

    const uint64_t remaining = info.size() > next_entry_index ? info.size() - next_entry_index : 0;
    const uint64_t to_copy = std::min<uint64_t>(remaining, out_entries.size());

    for (uint64_t i = 0; i < to_copy; ++i) {
        out_entries[i] = info[next_entry_index + i];
    }
    next_entry_index += to_copy;
    *out_count = to_copy;

    R_SUCCEED();
}

void ISaveDataInfoReader::Serialize(SaveState::Archive& ar) {
    ar(next_entry_index);
    next_entry_index = std::min<uint64_t>(next_entry_index, info.size());
}

} // namespace Service::FileSystem
