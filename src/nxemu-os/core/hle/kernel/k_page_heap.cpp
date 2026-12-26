// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "core/core.h"
#include "core/hle/kernel/k_page_heap.h"
#include "yuzu_common/logging/log.h"

namespace Kernel {

void KPageHeap::Initialize(KPhysicalAddress address, size_t size,
                           KVirtualAddress /*management_address*/, size_t management_size,
                           const size_t* block_shifts, size_t num_block_shifts) {
    // Check our assumptions.
    ASSERT(Common::IsAligned(address.GetValue(), PageSize));
    ASSERT(Common::IsAligned(size, PageSize));
    ASSERT(0 < num_block_shifts && num_block_shifts <= NumMemoryBlockPageShifts);

    // Set our members.
    m_heap_address = address;
    m_heap_size = size;
    m_num_blocks = num_block_shifts;

    // Setup bitmaps.
    m_management_data.resize(management_size / sizeof(uint64_t));
    uint64_t* cur_bitmap_storage{m_management_data.data()};
    for (size_t i = 0; i < num_block_shifts; i++) {
        const size_t cur_block_shift = block_shifts[i];
        const size_t next_block_shift = (i != num_block_shifts - 1) ? block_shifts[i + 1] : 0;
        cur_bitmap_storage = m_blocks[i].Initialize(m_heap_address, m_heap_size, cur_block_shift,
                                                    next_block_shift, cur_bitmap_storage);
    }

    // Ensure we didn't overextend our bounds.
    ASSERT(cur_bitmap_storage <= m_management_data.data() + m_management_data.size());

    // Every page starts allocated; the initial frees count them.
    if (Common::IsAligned(m_heap_address.GetValue(), size_t{1} << GranuleShift) &&
        Common::IsAligned(m_heap_size, size_t{1} << GranuleShift)) {
        m_granule_free_pages.assign(m_heap_size >> GranuleShift, 0);
        m_granule_release_state.assign(m_heap_size >> GranuleShift, 0);
    }
}

void KPageHeap::TrackPages(KPhysicalAddress addr, size_t num_pages, bool freed) {
    if (m_granule_free_pages.empty() || num_pages == 0) {
        return;
    }
    size_t page = (addr - m_heap_address) / PageSize;
    const size_t end = page + num_pages;
    while (page < end) {
        const size_t granule = page / GranulePages;
        const size_t granule_end = std::min(end, (granule + 1) * GranulePages);
        const uint8_t count = static_cast<uint8_t>(granule_end - page);
        uint8_t& free_pages = m_granule_free_pages[granule];
        if (freed ? free_pages + count > GranulePages : free_pages < count) {
            // Never expected; stop tracking rather than ever release memory in use.
            LOG_ERROR(Kernel, "Page heap granule accounting broke at {:#x}; release disabled",
                      addr.GetValue());
            m_granule_free_pages.clear();
            m_granule_release_state.clear();
            m_num_free_granules = 0;
            return;
        }
        if (!freed && free_pages == GranulePages) {
            --m_num_free_granules;
            m_granule_release_state[granule] = 0;
        }
        free_pages = static_cast<uint8_t>(freed ? free_pages + count : free_pages - count);
        if (freed && free_pages == GranulePages) {
            ++m_num_free_granules;
        }
        page = granule_end;
    }
}

size_t KPageHeap::GetNumFreePages() const {
    size_t num_free = 0;

    for (size_t i = 0; i < m_num_blocks; i++) {
        num_free += m_blocks[i].GetNumFreePages();
    }

    return num_free;
}

KPhysicalAddress KPageHeap::AllocateByLinearSearch(int32_t index) {
    const size_t needed_size = m_blocks[index].GetSize();

    for (int32_t i = index; i < static_cast<int32_t>(m_num_blocks); i++) {
        if (const KPhysicalAddress addr = m_blocks[i].PopBlock(false); addr != 0) {
            this->TrackPages(addr, needed_size / PageSize, false);
            if (const size_t allocated_size = m_blocks[i].GetSize(); allocated_size > needed_size) {
                this->ReturnToFreeList(addr + needed_size, (allocated_size - needed_size) / PageSize);
            }
            return addr;
        }
    }

    return 0;
}

KPhysicalAddress KPageHeap::AllocateByRandom(int32_t index, size_t num_pages, size_t align_pages) {
    // Get the size and required alignment.
    const size_t needed_size = num_pages * PageSize;
    const size_t align_size = align_pages * PageSize;

    // Determine meta-alignment of our desired alignment size.
    const size_t align_shift = std::countr_zero(align_size);

    // Decide on a block to allocate from.
    constexpr size_t MinimumPossibleAlignmentsForRandomAllocation = 4;
    {
        // By default, we'll want to look at all blocks larger than our current one.
        int32_t max_blocks = static_cast<int32_t>(m_num_blocks);

        // Determine the maximum block we should try to allocate from.
        size_t possible_alignments = 0;
        for (int32_t i = index; i < max_blocks; ++i) {
            // Add the possible alignments from blocks at the current size.
            possible_alignments += (1 + ((m_blocks[i].GetSize() - needed_size) >> align_shift)) *
                                   m_blocks[i].GetNumFreeBlocks();

            // If there are enough possible alignments, we don't need to look at larger blocks.
            if (possible_alignments >= MinimumPossibleAlignmentsForRandomAllocation) {
                max_blocks = i + 1;
                break;
            }
        }

        // If we have any possible alignments which require a larger block, we need to pick one.
        if (possible_alignments > 0 && index + 1 < max_blocks) {
            // Select a random alignment from the possibilities.
            const size_t rnd = m_rng.GenerateRandom(possible_alignments);

            // Determine which block corresponds to the random alignment we chose.
            possible_alignments = 0;
            for (int32_t i = index; i < max_blocks; ++i) {
                // Add the possible alignments from blocks at the current size.
                possible_alignments +=
                    (1 + ((m_blocks[i].GetSize() - needed_size) >> align_shift)) *
                    m_blocks[i].GetNumFreeBlocks();

                // If the current block gets us to our random choice, use the current block.
                if (rnd < possible_alignments) {
                    index = i;
                    break;
                }
            }
        }
    }

    // Pop a block from the index we selected.
    if (KPhysicalAddress addr = m_blocks[index].PopBlock(true); addr != 0) {
        // Determine how much size we have left over.
        if (const size_t leftover_size = m_blocks[index].GetSize() - needed_size;
            leftover_size > 0) {
            // Determine how many valid alignments we can have.
            const size_t possible_alignments = 1 + (leftover_size >> align_shift);

            // Select a random valid alignment.
            const size_t random_offset = m_rng.GenerateRandom(possible_alignments) << align_shift;

            // Free memory before the random offset.
            if (random_offset != 0) {
                this->ReturnToFreeList(addr, random_offset / PageSize);
            }

            // Advance our block by the random offset.
            addr += random_offset;

            // Free memory after our allocated block.
            if (random_offset != leftover_size) {
                this->ReturnToFreeList(addr + needed_size, (leftover_size - random_offset) / PageSize);
            }
        }

        this->TrackPages(addr, num_pages, false);
        // Return the block we allocated.
        return addr;
    }

    return 0;
}

void KPageHeap::FreeBlock(KPhysicalAddress block, int32_t index) {
    do {
        block = m_blocks[index++].PushBlock(block);
    } while (block != 0);
}

void KPageHeap::Free(KPhysicalAddress addr, size_t num_pages) {
    // Freeing no pages is a no-op.
    this->TrackPages(addr, num_pages, true);
    this->ReturnToFreeList(addr, num_pages);
}

void KPageHeap::ReturnToFreeList(KPhysicalAddress addr, size_t num_pages) {
    if (num_pages == 0) {
        return;
    }

    // Find the largest block size that we can free, and free as many as possible.
    int32_t big_index = static_cast<int32_t>(m_num_blocks) - 1;
    const KPhysicalAddress start = addr;
    const KPhysicalAddress end = addr + num_pages * PageSize;
    KPhysicalAddress before_start = start;
    KPhysicalAddress before_end = start;
    KPhysicalAddress after_start = end;
    KPhysicalAddress after_end = end;
    while (big_index >= 0) {
        const size_t block_size = m_blocks[big_index].GetSize();
        const KPhysicalAddress big_start = Common::AlignUp(start.GetValue(), block_size);
        const KPhysicalAddress big_end = Common::AlignDown(end.GetValue(), block_size);
        if (big_start < big_end) {
            // Free as many big blocks as we can.
            for (auto block = big_start; block < big_end; block += block_size) {
                this->FreeBlock(block, big_index);
            }
            before_end = big_start;
            after_start = big_end;
            break;
        }
        big_index--;
    }
    ASSERT(big_index >= 0);

    // Free space before the big blocks.
    for (int32_t i = big_index - 1; i >= 0; i--) {
        const size_t block_size = m_blocks[i].GetSize();
        while (before_start + block_size <= before_end) {
            before_end -= block_size;
            this->FreeBlock(before_end, i);
        }
    }

    // Free space after the big blocks.
    for (int32_t i = big_index - 1; i >= 0; i--) {
        const size_t block_size = m_blocks[i].GetSize();
        while (after_start + block_size <= after_end) {
            this->FreeBlock(after_start, i);
            after_start += block_size;
        }
    }
}

size_t KPageHeap::CalculateManagementOverheadSize(size_t region_size, const size_t* block_shifts,
                                                  size_t num_block_shifts) {
    size_t overhead_size = 0;
    for (size_t i = 0; i < num_block_shifts; i++) {
        const size_t cur_block_shift = block_shifts[i];
        const size_t next_block_shift = (i != num_block_shifts - 1) ? block_shifts[i + 1] : 0;
        overhead_size += KPageHeap::Block::CalculateManagementOverheadSize(
            region_size, cur_block_shift, next_block_shift);
    }
    return Common::AlignUp(overhead_size, PageSize);
}

} // namespace Kernel
