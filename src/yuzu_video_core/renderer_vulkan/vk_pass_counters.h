// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifndef NXEMU_VK_PASS_PROFILE
#define PASS_CALLER_PARAM
#define PASS_CALLER
#else
#define PASS_CALLER_PARAM , const std::source_location& caller = std::source_location::current()
#define PASS_CALLER , caller

#include <algorithm>
#include <bit>
#include <map>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <cstdint>
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Counts the render passes of the guest, what ends them and the attachments they store for
/// nothing. Used by one thread.
class PassCounters {
public:
    /// Bits of the attachments a draw writes: the color slots, then depth and stencil
    static constexpr uint32_t DEPTH_STENCIL = 1U << 8;
    static constexpr uint32_t ALL = ~0U;

    void Begin(VkFramebuffer framebuffer, uint64_t pixels, uint32_t images) {
        ++passes;
        if (framebuffer == last_framebuffer && last_end) {
            // Nothing was drawn elsewhere: the pass goes on after an interruption
            ++last_end->resumed;
            last_end->reloaded_pixels += pixels * images;
        }
        last_framebuffer = framebuffer;
        attachment_pixels = pixels;
        num_images = images;
        written = 0;
        draws = 0;
    }

    /// Something other than a draw of the guest uses the pass
    void WriteAll() {
        written = ALL;
    }

    void Draw(uint32_t written_attachments) {
        ++total_draws;
        ++draws;
        written |= written_attachments;
    }

    void End(const std::source_location& where, uint32_t color_mask, bool has_depth) {
        last_end = &ends[{where.file_name(), where.line()}];
        last_end->function = where.function_name();
        ++last_end->passes;
        single_draw_passes += draws == 1 ? 1 : 0;
        stored_pixels += attachment_pixels * num_images;
        if (written == ALL) {
            return;
        }
        uint32_t unwritten = has_depth && (written & DEPTH_STENCIL) == 0 ? 1U : 0U;
        unwritten += static_cast<uint32_t>(std::popcount(color_mask & ~written));
        unwritten_pixels += attachment_pixels * unwritten;
    }

    /// Ends a frame. Empty but once every REPORT_FRAMES.
    [[nodiscard]] std::string Frame() {
        if (++frames < REPORT_FRAMES) {
            return {};
        }
        const auto per_frame = [this](uint64_t value) {
            return static_cast<double>(value) / static_cast<double>(frames);
        };
        std::string text = fmt::format(
            "Passes per frame: {:.1f}, with one draw {:.1f}, draws {:.1f}, stored {:.1f} Mpixels, "
            "of which not written {:.1f}",
            per_frame(passes), per_frame(single_draw_passes), per_frame(total_draws),
            per_frame(stored_pixels) / 1e6, per_frame(unwritten_pixels) / 1e6);
        std::vector<std::pair<Location, PassEnd>> sorted(ends.begin(), ends.end());
        std::ranges::sort(sorted, std::ranges::greater{},
                          [](const auto& entry) { return entry.second.reloaded_pixels; });
        for (const auto& [where, end] : sorted) {
            const std::string_view file{where.first};
            text += fmt::format("\n  {}:{} ended {:.1f}, resumed {:.1f}, reloads {:.2f} Mpixels ({})",
                                file.substr(file.find_last_of("/\\") + 1), where.second,
                                per_frame(end.passes), per_frame(end.resumed),
                                per_frame(end.reloaded_pixels) / 1e6, end.function);
        }
        *this = PassCounters{};
        return text;
    }

private:
    static constexpr uint64_t REPORT_FRAMES = 60;

    using Location = std::pair<const char*, uint32_t>;
    struct PassEnd {
        const char* function{};
        uint64_t passes{};
        uint64_t resumed{};
        uint64_t reloaded_pixels{};
    };

    std::map<Location, PassEnd> ends;
    PassEnd* last_end{};
    VkFramebuffer last_framebuffer{};
    uint64_t frames{};
    uint64_t passes{};
    uint64_t single_draw_passes{};
    uint64_t total_draws{};
    uint64_t stored_pixels{};
    uint64_t unwritten_pixels{};
    uint64_t attachment_pixels{};
    uint32_t num_images{};
    uint32_t written{};
    uint32_t draws{};
};

} // namespace Vulkan

#endif
