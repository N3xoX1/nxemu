// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <span>

#include "core/file_sys/errors.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"
#include "core/save_state/archive.h"
#include "module_common/log.h"

namespace Service::FileSystem {

IMultiCommitManager::IMultiCommitManager(Core::System& system_)
    : ServiceFramework{system_, "IMultiCommitManager"} {
    static const FunctionInfo functions[] = {
        {1, D<&IMultiCommitManager::Add>, "Add"},
        {2, D<&IMultiCommitManager::Commit>, "Commit"},
    };
    RegisterHandlers(functions);
}

IMultiCommitManager::~IMultiCommitManager() = default;

Result IMultiCommitManager::Add(std::shared_ptr<IFileSystem> filesystem) {
    LOG_DEBUG(Service_FS, "called");
    R_UNLESS(filesystem != nullptr, FileSys::ResultNullptrArgument);

    filesystems.push_back(std::move(filesystem));
    R_SUCCEED();
}

Result IMultiCommitManager::Commit() {
    LOG_DEBUG(Service_FS, "called, filesystems={}", filesystems.size());
    R_SUCCEED_IF(filesystems.empty());

    R_RETURN(filesystems.front()->CommitWith(std::span{filesystems}.subspan(1)));
}

void IMultiCommitManager::Serialize(SaveState::Archive& ar) {
    filesystems.resize(ar.Count(filesystems.size()));
    for (std::shared_ptr<IFileSystem>& filesystem : filesystems) {
        ar.Handler(filesystem);
    }
}

} // namespace Service::FileSystem
