// SPDX-FileCopyrightText: 2022 yuzu Emulator Project
// SPDX-FileCopyrightText: 2022 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <array>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "core/hle/service/nvdrv/core/host1x_mappings.h"
#include "common/state_archive.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include <nxemu-module-spec/video.h>

namespace SaveState {
class Archive;
}

namespace Kernel {
class KProcess;
}

namespace Tegra::Host1x {
class Host1x;
} // namespace Tegra::Host1x

namespace Service::Nvidia::NvCore {

class HeapMapper;
class NvMap;
class SyncpointManager;

struct ContainerImpl;

struct SessionId {
    size_t id;
};

struct Session {
    Session(SessionId id_, Kernel::KProcess* process_, Core::Asid asid_, IVideo& video_);
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    SessionId id;
    Kernel::KProcess* process;
    Core::Asid asid;
    bool has_preallocated_area{};
    std::unique_ptr<HeapMapper> mapper{};
    std::atomic_bool is_active{};
    std::mutex nvmap_mutex; //!< Serializes guest reference creation with session closure.
    int32_t ref_count{};
    IVideo& video;
};

class Container {
public:
    explicit Container(IVideo & video);
    ~Container();

    SessionId OpenSession(Kernel::KProcess* process);
    void CloseSession(SessionId id);

    std::shared_ptr<Session> GetSessionReference(SessionId id);

    /// Forgets everything that the process opened, before a state is loaded.
    void ResetToLoad();
    /// Saves or loads the sessions, the memory they share with the GPU and the state of the GPU.
    void Serialize(SaveState::Archive& ar);
    /// A session as its number. A session that is closed becomes an empty pointer.
    void SerializeReference(SaveState::Archive& ar, std::shared_ptr<Session>& session);
    void SerializeReferences(SaveState::Archive& ar,
                             std::unordered_map<DeviceFD, std::weak_ptr<Session>>& sessions);

    NvMap& GetNvMapFile();

    const NvMap& GetNvMapFile() const;

    SyncpointManager& GetSyncpointManager();

    const SyncpointManager& GetSyncpointManager() const;

    struct Host1xDeviceFileData {
        Host1xMappings mappings;
        std::unordered_map<DeviceFD, uint32_t> fd_to_id{};
        std::deque<uint32_t> syncpts_accumulated{};
        uint32_t nvdec_next_id{};
        uint32_t vic_next_id{};

        // The mappings are saved by the devices that made them.
        void Serialize(Common::StateArchive& ar) {
            ar(fd_to_id, syncpts_accumulated, nvdec_next_id, vic_next_id);
        }
    };

    struct ZbcColorEntry {
        std::array<uint32_t, 4> color_ds{};
        std::array<uint32_t, 4> color_l2{};
        uint32_t format{};
        uint32_t ref_cnt{};

        void Serialize(Common::StateArchive& ar) {
            ar(color_ds, color_l2, format, ref_cnt);
        }
    };

    struct ZbcDepthEntry {
        uint32_t depth{};
        uint32_t format{};
        uint32_t ref_cnt{};

        void Serialize(Common::StateArchive& ar) {
            ar(depth, format, ref_cnt);
        }
    };

    struct ZbcState {
        static constexpr uint32_t TableSize = 15;

        std::mutex mutex;
        std::array<ZbcColorEntry, TableSize> color_table{};
        std::array<ZbcDepthEntry, TableSize> depth_table{};
        uint32_t max_used_color_index{};
        uint32_t max_used_depth_index{};

        void Serialize(Common::StateArchive& ar) {
            ar(color_table, depth_table, max_used_color_index, max_used_depth_index);
        }
    };

    Host1xDeviceFileData& Host1xDeviceFile();

    const Host1xDeviceFileData& Host1xDeviceFile() const;

    ZbcState& Zbc();
    const ZbcState& Zbc() const;

private:
    std::unique_ptr<ContainerImpl> impl;
};

} // namespace Service::Nvidia::NvCore
