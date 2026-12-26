// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include <cstdint>

namespace Service::HID {

template <typename State>
struct AtomicStorage {
    int64_t sampling_number;
    State state;
};

template <typename State, std::size_t max_buffer_size>
struct Lifo {
    int64_t timestamp{};
    int64_t total_buffer_count = static_cast<int64_t>(max_buffer_size);
    int64_t buffer_tail{};
    int64_t buffer_count{};
    std::array<AtomicStorage<State>, max_buffer_size> entries{};

    const AtomicStorage<State>& ReadCurrentEntry() const {
        return entries[buffer_tail];
    }

    const AtomicStorage<State>& ReadPreviousEntry() const {
        return entries[GetPreviousEntryIndex()];
    }

    std::size_t GetPreviousEntryIndex() const {
        return static_cast<size_t>((buffer_tail + max_buffer_size - 1) % max_buffer_size);
    }

    std::size_t GetNextEntryIndex() const {
        return static_cast<size_t>((buffer_tail + 1) % max_buffer_size);
    }

    void WriteNextEntry(const State& new_state) {
        if (buffer_count < static_cast<int64_t>(max_buffer_size) - 1) {
            buffer_count++;
        }
        buffer_tail = GetNextEntryIndex();
        entries[buffer_tail].sampling_number = new_state.sampling_number << 1;
        entries[buffer_tail].state = new_state;
    }
};

} // namespace Service::HID
