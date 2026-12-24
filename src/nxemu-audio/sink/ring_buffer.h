// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>
#include <vector>

// Single producer, single consumer.
template <typename T, uint64_t capacity>
class RingBuffer
{
    static constexpr uint64_t slot_size = sizeof(T);
    static_assert(std::is_trivial_v<T>);
    static_assert(capacity < std::numeric_limits<uint64_t>::max() / 2);
    static_assert((capacity & (capacity - 1)) == 0, "capacity must be a power of two");
    static_assert(std::atomic<uint64_t>::is_always_lock_free);

public:
    // Returns the number of slots pushed, fewer when the buffer is full.
    uint64_t Push(const void * new_slots, uint64_t slot_count)
    {
        const uint64_t write_index = m_write_index.load();
        const uint64_t slots_free = capacity + m_read_index.load() - write_index;
        const uint64_t push_count = std::min(slot_count, slots_free);

        const uint64_t pos = write_index % capacity;
        const uint64_t first_copy = std::min(capacity - pos, push_count);
        const uint64_t second_copy = push_count - first_copy;

        const char * in = static_cast<const char *>(new_slots);
        std::memcpy(m_data.data() + pos, in, first_copy * slot_size);
        in += first_copy * slot_size;
        std::memcpy(m_data.data(), in, second_copy * slot_size);

        m_write_index.store(write_index + push_count);

        return push_count;
    }

    uint64_t Push(std::span<const T> input)
    {
        return Push(input.data(), static_cast<uint64_t>(input.size()));
    }

    uint64_t Pop(void * output, uint64_t max_slots = ~uint64_t{0})
    {
        const uint64_t read_index = m_read_index.load();
        const uint64_t slots_filled = m_write_index.load() - read_index;
        const uint64_t pop_count = std::min(slots_filled, max_slots);

        const uint64_t pos = read_index % capacity;
        const uint64_t first_copy = std::min(capacity - pos, pop_count);
        const uint64_t second_copy = pop_count - first_copy;

        char * out = static_cast<char *>(output);
        std::memcpy(out, m_data.data() + pos, first_copy * slot_size);
        out += first_copy * slot_size;
        std::memcpy(out, m_data.data(), second_copy * slot_size);

        m_read_index.store(read_index + pop_count);

        return pop_count;
    }

    std::vector<T> Pop(uint64_t max_slots = ~uint64_t{0})
    {
        std::vector<T> out(std::min(max_slots, capacity));
        const uint64_t count = Pop(out.data(), static_cast<uint64_t>(out.size()));
        out.resize(count);
        return out;
    }

    [[nodiscard]] uint64_t Size() const
    {
        return m_write_index.load() - m_read_index.load();
    }

    [[nodiscard]] constexpr uint64_t Capacity() const
    {
        return capacity;
    }

private:
    static constexpr uint64_t destructive_interference_size = 128;
    alignas(destructive_interference_size) std::atomic<uint64_t> m_read_index{0};
    alignas(destructive_interference_size) std::atomic<uint64_t> m_write_index{0};

    std::array<T, capacity> m_data;
};
