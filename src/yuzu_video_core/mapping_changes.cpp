// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <utility>

#include "yuzu_video_core/mapping_changes.h"
#include "yuzu_video_core/memory_manager.h"

namespace Tegra {

namespace {
void Apply(const MappingChange& change) {
    switch (change.type) {
    case MappingChange::Type::Map:
        change.memory->Map(change.gpu_addr, change.dev_addr, change.size, change.kind,
                           change.is_big_pages);
        break;
    case MappingChange::Type::MapSparse:
        change.memory->MapSparse(change.gpu_addr, change.size, change.is_big_pages);
        break;
    case MappingChange::Type::Unmap:
        change.memory->Unmap(change.gpu_addr, change.size);
        break;
    }
}
} // namespace

MappingChanges::Result MappingChanges::TryQueue(const MappingChange& change) {
    std::scoped_lock lock{mutex};
    MappingEffect effect = change.memory->EffectOf(change);
    for (const auto& [other, submission] : queued) {
        if (effect == MappingEffect::RemovesMemory) {
            break;
        }
        if (other.memory != change.memory || other.gpu_addr >= change.gpu_addr + change.size ||
            change.gpu_addr >= other.gpu_addr + other.size) {
            continue;
        }
        const bool keeps_memory =
            other.type != MappingChange::Type::Map ||
            (change.type == MappingChange::Type::Map &&
             change.dev_addr - change.gpu_addr == other.dev_addr - other.gpu_addr);
        effect = keeps_memory ? MappingEffect::KeepsMemory : MappingEffect::RemovesMemory;
    }
    switch (effect) {
    case MappingEffect::None:
        return Result::Done;
    case MappingEffect::KeepsMemory:
        queued.push_back({change, current_submission});
        return Result::Queued;
    case MappingEffect::RemovesMemory:
        break;
    }
    return Result::MustApplyNow;
}

void MappingChanges::NextSubmission() {
    std::scoped_lock lock{mutex};
    ++current_submission;
}

uint64_t MappingChanges::Submission() const {
    std::scoped_lock lock{mutex};
    return current_submission;
}

bool MappingChanges::HasQueued(uint64_t submission) const {
    std::scoped_lock lock{mutex};
    return !queued.empty() && queued.front().submission <= submission;
}

void MappingChanges::ApplyNow(const MappingChange& change) {
    std::scoped_lock lock{mutex};
    // Backwards: a change also needs those before it that it overlaps. All of them together cover a
    // single range, as each one overlaps the range of those found so far.
    GPUVAddr begin = change.gpu_addr;
    GPUVAddr end = change.gpu_addr + change.size;
    std::vector<MappingChange> needed;
    for (size_t i = queued.size(); i-- > 0;) {
        MappingChange& other = queued[i].change;
        const GPUVAddr other_end = other.gpu_addr + other.size;
        if (other.memory != change.memory || other.gpu_addr >= end || begin >= other_end) {
            continue;
        }
        begin = std::min(begin, other.gpu_addr);
        end = std::max(end, other_end);
        needed.push_back(std::move(other));
        other.memory.reset();
    }
    if (!needed.empty()) {
        std::erase_if(queued, [](const QueuedChange& other) { return !other.change.memory; });
        for (size_t i = needed.size(); i-- > 0;) {
            Apply(needed[i]);
        }
        change.memory->FinishChanges();
    }
    Apply(change);
    change.memory->FinishChanges();
}

void MappingChanges::ApplyQueued(uint64_t submission) {
    std::scoped_lock lock{mutex};
    size_t count = 0;
    while (count < queued.size() && queued[count].submission <= submission) {
        Apply(queued[count++].change);
    }
    if (count != 0) {
        queued[count - 1].change.memory->FinishChanges();
        queued.erase(queued.begin(), queued.begin() + count);
    }
}

} // namespace Tegra
