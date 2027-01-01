// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <mutex>

#include "common/range_sets.h"
#include <cstdint>
#include "common/range_sets.inc"
#include "core/hle/service/nvdrv/core/heap_mapper.h"
#include "core/save_state/archive.h"
#include <nxemu-module-spec/video.h>

namespace Service::Nvidia::NvCore {

struct HeapMapper::HeapMapperInternal {
    HeapMapperInternal(IVideo & video_) : video{video_} {}
    ~HeapMapperInternal() = default;

    Common::RangeSet<uint64_t> m_temporary_set;
    Common::OverlapRangeSet<uint64_t> m_mapped_ranges;
    IVideo & video;
    std::mutex m_guard;
};

HeapMapper::HeapMapper(uint64_t start_vaddress, uint64_t start_daddress, size_t size, Core::Asid asid, IVideo & video) : 
    m_vaddress{start_vaddress}, 
    m_daddress{start_daddress}, 
    m_size{size}, 
    m_asid{asid}
{
    m_internal = std::make_unique<HeapMapperInternal>(video);
}

HeapMapper::~HeapMapper() {
    // Unmap whatever has been mapped.
    m_internal->m_mapped_ranges.ForEach([this](uint64_t start_addr, uint64_t end_addr, int32_t count) {
        const size_t sub_size = end_addr - start_addr;
        const size_t offset = start_addr - m_vaddress;
        m_internal->video.Host1xMemoryUnmap(m_daddress + offset, sub_size);
    });
}

uint64_t HeapMapper::Map(uint64_t start, size_t size) {
    std::scoped_lock lk(m_internal->m_guard);
    // Add the mapping range to a temporary range set.
    m_internal->m_temporary_set.Clear();
    m_internal->m_temporary_set.Add(start, size);

    // Remove anything that's already mapped from the temporary range set.
    m_internal->m_mapped_ranges.ForEachInRange(
        start, size, [this](uint64_t start_addr, uint64_t end_addr, int32_t) {
            m_internal->m_temporary_set.Subtract(start_addr, end_addr - start_addr);
        });

    // Map anything that has not been mapped yet.
    m_internal->m_temporary_set.ForEach([this](uint64_t start_addr, uint64_t end_addr) {
        const size_t sub_size = end_addr - start_addr;
        const size_t offset = start_addr - m_vaddress;
        m_internal->video.Host1xMemoryMap(m_daddress + offset, m_vaddress + offset, sub_size, m_asid.id, false);
    });

    // Add the mapping range to the split map, to register the map and overlaps.
    m_internal->m_mapped_ranges.Add(start, size);
    m_internal->m_temporary_set.Clear();
    return m_daddress + static_cast<uint64_t>(start - m_vaddress);
}

void HeapMapper::Unmap(uint64_t start, size_t size) {
    std::scoped_lock lk(m_internal->m_guard);

    // Just subtract the range and whatever is deleted, unmap it.
    m_internal->m_mapped_ranges.Subtract(start, size, [this](uint64_t start_addr, uint64_t end_addr) {
        const size_t sub_size = end_addr - start_addr;
        const size_t offset = start_addr - m_vaddress;
        m_internal->video.Host1xMemoryUnmap(m_daddress + offset, sub_size);
    });
}

void HeapMapper::Serialize(SaveState::Archive& ar, std::unique_ptr<HeapMapper>& mapper,
                           Core::Asid asid, IVideo& video) {
    uint64_t vaddress = mapper ? mapper->m_vaddress : 0;
    uint64_t daddress = mapper ? mapper->m_daddress : 0;
    uint64_t region_size = mapper ? mapper->m_size : 0;
    std::vector<std::pair<uint64_t, std::pair<uint64_t, int32_t>>> ranges;
    if (ar.IsSaving()) {
        mapper->m_internal->m_mapped_ranges.ForEach(
            [&](uint64_t start_addr, uint64_t end_addr, int32_t count) {
                ranges.push_back({start_addr, {end_addr, count}});
            });
    }
    ar(vaddress, daddress, region_size, ranges);
    if (ar.IsLoading()) {
        mapper = std::make_unique<HeapMapper>(vaddress, daddress, region_size, asid, video);
        for (const auto& [start_addr, end] : ranges) {
            for (int32_t i = 0; i < end.second; ++i) {
                mapper->m_internal->m_mapped_ranges.Add(start_addr, end.first - start_addr);
            }
        }
    }
}

} // namespace Service::Nvidia::NvCore
