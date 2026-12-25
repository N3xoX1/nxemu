// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <cstdint>
#include "core/hle/result.h"
#include "core/hle/service/bcat/bcat_types.h"
#include "core/hle/service/kernel_helpers.h"

namespace Core {
class System;
}

namespace Kernel {
class KernelCore;
class KEvent;
class KReadableEvent;
} // namespace Kernel

namespace Service::BCAT {

// A class to manage the signalling to the game about BCAT download progress.
// Some of this class is implemented in module.cpp to avoid exposing the implementation structure.
class ProgressServiceBackend {
    friend class IBcatService;

public:
    ~ProgressServiceBackend();

    // Sets the number of bytes total in the entire download.
    void SetTotalSize(uint64_t size);

    // Notifies the application that the backend has started connecting to the server.
    void StartConnecting();
    // Notifies the application that the backend has begun accumulating and processing metadata.
    void StartProcessingDataList();

    // Notifies the application that a file is starting to be downloaded.
    void StartDownloadingFile(std::string_view dir_name, std::string_view file_name, uint64_t file_size);
    // Updates the progress of the current file to the size passed.
    void UpdateFileProgress(uint64_t downloaded);
    // Notifies the application that the current file has completed download.
    void FinishDownloadingFile();

    // Notifies the application that all files in this directory have completed and are being
    // finalized.
    void CommitDirectory(std::string_view dir_name);

    // Notifies the application that the operation completed with result code result.
    void FinishDownload(Result result);

private:
    explicit ProgressServiceBackend(Core::System& system, std::string_view event_name);

    Kernel::KReadableEvent& GetEvent();
    DeliveryCacheProgressImpl& GetImpl();

    void SignalUpdate();

    KernelHelpers::ServiceContext service_context;

    DeliveryCacheProgressImpl impl{};
    Kernel::KEvent* update_event;
};

class BcatBackend {
public:
    BcatBackend();
    ~BcatBackend();

    // Called when the backend is needed to synchronize the data for the game with title ID and
    // version in title. A ProgressServiceBackend object is provided to alert the application of
    // status.
    bool Synchronize(TitleIDVersion title, ProgressServiceBackend& progress);
    // Very similar to Synchronize, but only for the directory provided. Backends should not alter
    // the data for any other directories.
    bool SynchronizeDirectory(TitleIDVersion title, std::string name, ProgressServiceBackend& progress);

    // Removes all cached data associated with title id provided.
    bool Clear(uint64_t title_id);

    // Sets the BCAT Passphrase to be used with the associated title ID.
    void SetPassphrase(uint64_t title_id, const Passphrase& passphrase);

    // Gets the launch parameter used by AM associated with the title ID and version provided.
    std::optional<std::vector<uint8_t>> GetLaunchParameter(TitleIDVersion title);
};

} // namespace Service::BCAT
