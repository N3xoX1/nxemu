// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include <cstdint>

namespace Service::IRS {

template <typename State, std::size_t max_buffer_size>
struct Lifo {
    int64_t sampling_number{};
    int64_t buffer_count{};
    std::array<State, max_buffer_size> entries{};

    const State& ReadCurrentEntry() const {
        return entries[GetBufferTail()];
    }

    const State& ReadPreviousEntry() const {
        return entries[GetPreviousEntryIndex()];
    }

    int64_t GetBufferTail() const {
        return sampling_number % max_buffer_size;
    }

    std::size_t GetPreviousEntryIndex() const {
        return static_cast<size_t>((GetBufferTail() + max_buffer_size - 1) % max_buffer_size);
    }

    std::size_t GetNextEntryIndex() const {
        return static_cast<size_t>((GetBufferTail() + 1) % max_buffer_size);
    }

    void WriteNextEntry(const State& new_state) {
        if (buffer_count < static_cast<int64_t>(max_buffer_size)) {
            buffer_count++;
        }
        sampling_number++;
        entries[GetBufferTail()] = new_state;
    }
};

} // namespace Service::IRS
