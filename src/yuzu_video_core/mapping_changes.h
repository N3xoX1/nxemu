// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/pte_kind.h"

namespace Tegra {

class MemoryManager;

/// A change the guest asks for in a GPU address space
struct MappingChange {
    enum class Type { Map, MapSparse, Unmap };

    Type type;
    std::shared_ptr<MemoryManager> memory;
    GPUVAddr gpu_addr;
    DAddr dev_addr;
    uint64_t size;
    PTEKind kind;
    bool is_big_pages;
};

enum class MappingEffect {
    None,
    /// The pages that have memory keep the same
    KeepsMemory,
    RemovesMemory,
};

/// Keeps mapping changes until the GPU commands reach them, so the guest does not wait for the
/// queued GPU work. Changes that take memory away are never delayed: the guest may use this memory
/// for something else as soon as they return.
class MappingChanges {
public:
    enum class Result { Done, Queued, MustApplyNow };

    Result TryQueue(const MappingChange& change);

    /// Called before each submission of GPU commands
    void NextSubmission();
    uint64_t Submission() const;

    /// Whether changes asked for before a submission wait
    bool HasQueued(uint64_t submission) const;

    /// The callers of these two exclude the decode thread and the GPU thread
    void ApplyQueued(uint64_t submission);
    /// Also applies the queued changes of the same addresses, which come first. The others still
    /// wait: commands submitted before them may not have run.
    void ApplyNow(const MappingChange& change);

private:
    struct QueuedChange {
        MappingChange change;
        uint64_t submission;
    };

    /// Also protects the page tables between their writers and TryQueue
    mutable std::mutex mutex;
    /// In the order the guest asked for them
    std::vector<QueuedChange> queued;
    uint64_t current_submission = 0;
};

} // namespace Tegra
