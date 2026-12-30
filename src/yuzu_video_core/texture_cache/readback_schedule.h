// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace VideoCommon {

class ReadbackSchedule {
public:
    static constexpr uint64_t FRAMES_UNTIL_SETTLED = 64;
    static constexpr uint64_t FRAMES_UNTIL_OVERDUE = 8;

    void StartDrawing(uint64_t frame) noexcept {
        first_drawn_frame = frame;
        last_subresource_drawn = false;
        finished_drawing = false;
        const bool waiting_for_room = frames_without_room != 0;
        if (!waiting_for_room) {
            // A cache call since the last look can make a copy due in the same frame.
            next_look_frame = 0;
        }
    }

    void Draw(uint64_t frame, bool last_subresource) noexcept {
        if (finished_drawing) {
            StartDrawing(frame);
        }
        last_drawn_frame = frame;
        last_subresource_drawn |= last_subresource;
    }

    [[nodiscard]] bool FinishedDrawingAtFence(uint64_t frame) noexcept {
        // Games draw a mip chain over several fences, some without a draw in between, so a fence
        // alone does not end it.
        const bool in_later_frame = frame != first_drawn_frame;
        finished_drawing = last_subresource_drawn || in_later_frame;
        return finished_drawing;
    }

    [[nodiscard]] bool IsCopyDue(uint64_t read_hint, uint64_t frame) const noexcept {
        const bool first_drawing_since_hint = read_hint != copied_read_hint;
        const bool game_stopped_drawing = frame - last_drawn_frame >= FRAMES_UNTIL_SETTLED;
        return first_drawing_since_hint || game_stopped_drawing;
    }

    void NoteCopy(uint64_t read_hint) noexcept {
        copied_read_hint = read_hint;
        frames_without_room = 0;
    }

    void WaitUntilDue(uint64_t frame) noexcept {
        next_look_frame = frame + 1;
        frames_without_room = 0;
    }

    void WaitForRoom(uint64_t frame) noexcept {
        next_look_frame = frame + 1;
        ++frames_without_room;
    }

    [[nodiscard]] bool IsOverdue() const noexcept {
        return frames_without_room >= FRAMES_UNTIL_OVERDUE;
    }

    [[nodiscard]] bool IsWaiting(uint64_t frame) const noexcept {
        return frame < next_look_frame;
    }

private:
    uint64_t first_drawn_frame{};
    uint64_t last_drawn_frame{};
    uint64_t next_look_frame{};
    uint64_t copied_read_hint{};
    uint64_t frames_without_room{};
    bool last_subresource_drawn{};
    bool finished_drawing{};
};

class ReadbackBudget {
public:
    static constexpr uint64_t BYTES_PER_FRAME = 4 * 1024 * 1024;

    [[nodiscard]] bool HasRoom(uint64_t frame) const noexcept {
        return frame != spent_frame || spent_bytes < BYTES_PER_FRAME;
    }

    void Spend(uint64_t frame, uint64_t bytes) noexcept {
        spent_bytes = frame == spent_frame ? spent_bytes + bytes : bytes;
        spent_frame = frame;
    }

private:
    uint64_t spent_frame{};
    uint64_t spent_bytes{};
};

} // namespace VideoCommon
