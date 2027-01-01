// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>

#include "common/alignment.h"
#include "common/asserts.h"
#include "common/bit_util.h"
#include <cstdint>
#include "common/tiny_mt.h"
#include "core/hle/kernel/k_system_control.h"

namespace Common {
class StateArchive;
}

namespace Kernel {

class KPageBitmap {
public:
    class RandomBitGenerator {
    public:
        RandomBitGenerator() {
            // The same seed at each start gives the code of a game the same physical pages, which a
            // save state needs. The game cannot see physical addresses.
            m_rng.Initialize(0);
        }

        uint64_t SelectRandomBit(uint64_t bitmap) {
            uint64_t selected = 0;

            for (size_t cur_num_bits = Common::BitSize<decltype(bitmap)>() / 2; cur_num_bits != 0;
                 cur_num_bits /= 2) {
                const uint64_t high = (bitmap >> cur_num_bits);
                const uint64_t low = (bitmap & (~(UINT64_C(0xFFFFFFFFFFFFFFFF) << cur_num_bits)));

                // Choose high if we have high and (don't have low or select high randomly).
                if (high && (low == 0 || this->GenerateRandomBit())) {
                    bitmap = high;
                    selected += cur_num_bits;
                } else {
                    bitmap = low;
                    selected += 0;
                }
            }

            return selected;
        }

        uint64_t GenerateRandom(uint64_t max) {
            // Determine the number of bits we need.
            const uint64_t bits_needed = 1 + (Common::BitSize<decltype(max)>() - std::countl_zero(max));

            // Generate a random value of the desired bitwidth.
            const uint64_t rnd = this->GenerateRandomBits(static_cast<uint32_t>(bits_needed));

            // Adjust the value to be in range.
            return rnd - ((rnd / max) * max);
        }

    private:
        void RefreshEntropy() {
            m_entropy = m_rng.GenerateRandomU32();
            m_bits_available = static_cast<uint32_t>(Common::BitSize<decltype(m_entropy)>());
        }

        bool GenerateRandomBit() {
            if (m_bits_available == 0) {
                this->RefreshEntropy();
            }

            const bool rnd_bit = (m_entropy & 1) != 0;
            m_entropy >>= 1;
            --m_bits_available;
            return rnd_bit;
        }

        uint64_t GenerateRandomBits(uint32_t num_bits) {
            uint64_t result = 0;

            // Iteratively add random bits to our result.
            while (num_bits > 0) {
                // Ensure we have random bits to take from.
                if (m_bits_available == 0) {
                    this->RefreshEntropy();
                }

                // Determine how many bits to take this round.
                const auto cur_bits = std::min(num_bits, m_bits_available);

                // Generate mask for our current bits.
                const uint64_t mask = (static_cast<uint64_t>(1) << cur_bits) - 1;

                // Add bits to output from our entropy.
                result <<= cur_bits;
                result |= (m_entropy & mask);

                // Remove bits from our entropy.
                m_entropy >>= cur_bits;
                m_bits_available -= cur_bits;

                // Advance.
                num_bits -= cur_bits;
            }

            return result;
        }

    private:
        Common::TinyMT m_rng;
        uint32_t m_entropy{};
        uint32_t m_bits_available{};
    };

public:
    static constexpr size_t MaxDepth = 4;

public:
    KPageBitmap() = default;

    void Serialize(Common::StateArchive& ar);

    constexpr size_t GetNumBits() const {
        return m_num_bits;
    }
    constexpr int32_t GetHighestDepthIndex() const {
        return static_cast<int32_t>(m_used_depths) - 1;
    }

    uint64_t* Initialize(uint64_t* storage, size_t size) {
        // Initially, everything is un-set.
        m_num_bits = 0;

        // Calculate the needed bitmap depth.
        m_used_depths = static_cast<size_t>(GetRequiredDepth(size));
        ASSERT(m_used_depths <= MaxDepth);

        // Set the bitmap pointers.
        for (int32_t depth = this->GetHighestDepthIndex(); depth >= 0; depth--) {
            m_bit_storages[depth] = storage;
            size = Common::AlignUp(size, Common::BitSize<uint64_t>()) / Common::BitSize<uint64_t>();
            storage += size;
            m_end_storages[depth] = storage;
        }

        return storage;
    }

    int64_t FindFreeBlock(bool random) {
        uintptr_t offset = 0;
        int32_t depth = 0;

        if (random) {
            do {
                const uint64_t v = m_bit_storages[depth][offset];
                if (v == 0) {
                    // If depth is bigger than zero, then a previous level indicated a block was
                    // free.
                    ASSERT(depth == 0);
                    return -1;
                }
                offset = offset * Common::BitSize<uint64_t>() + m_rng.SelectRandomBit(v);
                ++depth;
            } while (depth < static_cast<int32_t>(m_used_depths));
        } else {
            do {
                const uint64_t v = m_bit_storages[depth][offset];
                if (v == 0) {
                    // If depth is bigger than zero, then a previous level indicated a block was
                    // free.
                    ASSERT(depth == 0);
                    return -1;
                }
                offset = offset * Common::BitSize<uint64_t>() + std::countr_zero(v);
                ++depth;
            } while (depth < static_cast<int32_t>(m_used_depths));
        }

        return static_cast<int64_t>(offset);
    }

    int64_t FindFreeRange(size_t count) {
        // Check that it is possible to find a range.
        const uint64_t* const storage_start = m_bit_storages[m_used_depths - 1];
        const uint64_t* const storage_end = m_end_storages[m_used_depths - 1];

        // If we don't have a storage to iterate (or want more blocks than fit in a single storage),
        // we can't find a free range.
        if (!(storage_start < storage_end && count <= Common::BitSize<uint64_t>())) {
            return -1;
        }

        // Walk the storages to select a random free range.
        const size_t options_per_storage = std::max<size_t>(Common::BitSize<uint64_t>() / count, 1);
        const size_t num_entries = std::max<size_t>(storage_end - storage_start, 1);

        const uint64_t free_mask = (static_cast<uint64_t>(1) << count) - 1;

        size_t num_valid_options = 0;
        int64_t chosen_offset = -1;
        for (size_t storage_index = 0; storage_index < num_entries; ++storage_index) {
            uint64_t storage = storage_start[storage_index];
            for (size_t option = 0; option < options_per_storage; ++option) {
                if ((storage & free_mask) == free_mask) {
                    // We've found a new valid option.
                    ++num_valid_options;

                    // Select the Kth valid option with probability 1/K. This leads to an overall
                    // uniform distribution.
                    if (num_valid_options == 1 || m_rng.GenerateRandom(num_valid_options) == 0) {
                        // This is our first option, so select it.
                        chosen_offset = storage_index * Common::BitSize<uint64_t>() + option * count;
                    }
                }
                storage >>= count;
            }
        }

        // Return the random offset we chose.*/
        return chosen_offset;
    }

    void SetBit(size_t offset) {
        this->SetBit(this->GetHighestDepthIndex(), offset);
        m_num_bits++;
    }

    void ClearBit(size_t offset) {
        this->ClearBit(this->GetHighestDepthIndex(), offset);
        m_num_bits--;
    }

    bool ClearRange(size_t offset, size_t count) {
        int32_t depth = this->GetHighestDepthIndex();
        uint64_t* bits = m_bit_storages[depth];
        size_t bit_ind = offset / Common::BitSize<uint64_t>();
        if (count < Common::BitSize<uint64_t>()) [[likely]] {
            const size_t shift = offset % Common::BitSize<uint64_t>();
            ASSERT(shift + count <= Common::BitSize<uint64_t>());
            // Check that all the bits are set.
            const uint64_t mask = ((uint64_t(1) << count) - 1) << shift;
            uint64_t v = bits[bit_ind];
            if ((v & mask) != mask) {
                return false;
            }

            // Clear the bits.
            v &= ~mask;
            bits[bit_ind] = v;
            if (v == 0) {
                this->ClearBit(depth - 1, bit_ind);
            }
        } else {
            ASSERT(offset % Common::BitSize<uint64_t>() == 0);
            ASSERT(count % Common::BitSize<uint64_t>() == 0);
            // Check that all the bits are set.
            size_t remaining = count;
            size_t i = 0;
            do {
                if (bits[bit_ind + i++] != ~uint64_t(0)) {
                    return false;
                }
                remaining -= Common::BitSize<uint64_t>();
            } while (remaining > 0);

            // Clear the bits.
            remaining = count;
            i = 0;
            do {
                bits[bit_ind + i] = 0;
                this->ClearBit(depth - 1, bit_ind + i);
                i++;
                remaining -= Common::BitSize<uint64_t>();
            } while (remaining > 0);
        }

        m_num_bits -= count;
        return true;
    }

private:
    void SetBit(int32_t depth, size_t offset) {
        while (depth >= 0) {
            size_t ind = offset / Common::BitSize<uint64_t>();
            size_t which = offset % Common::BitSize<uint64_t>();
            const uint64_t mask = uint64_t(1) << which;

            uint64_t* bit = std::addressof(m_bit_storages[depth][ind]);
            uint64_t v = *bit;
            ASSERT((v & mask) == 0);
            *bit = v | mask;
            if (v) {
                break;
            }
            offset = ind;
            depth--;
        }
    }

    void ClearBit(int32_t depth, size_t offset) {
        while (depth >= 0) {
            size_t ind = offset / Common::BitSize<uint64_t>();
            size_t which = offset % Common::BitSize<uint64_t>();
            const uint64_t mask = uint64_t(1) << which;

            uint64_t* bit = std::addressof(m_bit_storages[depth][ind]);
            uint64_t v = *bit;
            ASSERT((v & mask) != 0);
            v &= ~mask;
            *bit = v;
            if (v) {
                break;
            }
            offset = ind;
            depth--;
        }
    }

private:
    static constexpr int32_t GetRequiredDepth(size_t region_size) {
        int32_t depth = 0;
        while (true) {
            region_size /= Common::BitSize<uint64_t>();
            depth++;
            if (region_size == 0) {
                return depth;
            }
        }
    }

public:
    static constexpr size_t CalculateManagementOverheadSize(size_t region_size) {
        size_t overhead_bits = 0;
        for (int32_t depth = GetRequiredDepth(region_size) - 1; depth >= 0; depth--) {
            region_size =
                Common::AlignUp(region_size, Common::BitSize<uint64_t>()) / Common::BitSize<uint64_t>();
            overhead_bits += region_size;
        }
        return overhead_bits * sizeof(uint64_t);
    }

private:
    std::array<uint64_t*, MaxDepth> m_bit_storages{};
    std::array<uint64_t*, MaxDepth> m_end_storages{};
    RandomBitGenerator m_rng;
    size_t m_num_bits{};
    size_t m_used_depths{};
};

} // namespace Kernel
