// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <cstdint>

namespace VideoCommon {
struct ObservedReadbackRect {
    uint32_t x, y, width, height;
};

// Cover observed tiled bytes with rectangles in the linear GPU image. Keep the
// original full-image buffer stride so range publication can use the same offsets.
// nullopt selects the existing full copy for dense or overly fragmented coverage.
inline std::optional<std::vector<ObservedReadbackRect>> PlanObservedReadback(
    uint32_t row_bytes, uint32_t height, uint32_t block_height,
    std::span<const std::pair<uint64_t, uint64_t>> ranges, size_t max_rectangles = 64) {
    if (!row_bytes || row_bytes % 4 || !height || block_height > 5) return std::nullopt;
    const uint64_t width = row_bytes / 4;
    const uint64_t gobs_x = (uint64_t{row_bytes} + 63) / 64;
    const uint64_t column_bytes = 512ULL << block_height;
    const uint64_t block_bytes = gobs_x * column_bytes;
    std::vector<uint64_t> gobs;
    for (auto [offset, size] : ranges) {
        if (size > std::numeric_limits<uint64_t>::max() - offset) return std::nullopt;
        if (!size) continue;
        const uint64_t first = offset / 512, last = (offset + size - 1) / 512;
        if (last - first >= 8192 || gobs.size() + last - first + 1 > 8192) return std::nullopt;
        for (uint64_t gob = first; gob <= last; ++gob) gobs.push_back(gob);
    }
    std::ranges::sort(gobs);
    gobs.erase(std::unique(gobs.begin(), gobs.end()), gobs.end());
    std::vector<ObservedReadbackRect> rows;
    for (uint64_t gob : gobs) {
        const uint64_t byte = gob * 512;
        const uint64_t x = ((byte % block_bytes) / column_bytes) * 16;
        const uint64_t y = (byte / block_bytes) * (8ULL << block_height) +
                      ((byte % column_bytes) / 512) * 8;
        if (x >= width || y >= height) continue;
        rows.push_back({uint32_t(x), uint32_t(y), uint32_t(std::min<uint64_t>(16, width - x)),
                       uint32_t(std::min<uint64_t>(8, height - y))});
    }
    std::ranges::sort(rows, [](const auto& a, const auto& b) {
        return std::pair{a.y, a.x} < std::pair{b.y, b.x};
    });
    std::vector<ObservedReadbackRect>::iterator out = rows.begin();
    for (std::vector<ObservedReadbackRect>::iterator it = rows.begin(); it != rows.end(); ++it) {
        if (out != rows.begin() && (out - 1)->y == it->y &&
            (out - 1)->height == it->height && (out - 1)->x + (out - 1)->width == it->x) {
            (out - 1)->width += it->width;
        } else *out++ = *it;
    }
    rows.erase(out, rows.end());
    std::vector<ObservedReadbackRect> result;
    std::map<std::pair<uint32_t, uint32_t>, size_t> columns;
    uint64_t bytes{};
    for (const ObservedReadbackRect& row : rows) {
        bytes += uint64_t{row.width} * row.height * 4;
        const std::pair<uint32_t, uint32_t> key = std::pair{row.x, row.width};
        std::map<std::pair<uint32_t, uint32_t>, size_t>::iterator found = columns.find(key);
        if (found != columns.end() && result[found->second].y + result[found->second].height == row.y) {
            result[found->second].height += row.height;
        } else {
            if (result.size() >= max_rectangles) return std::nullopt;
            columns[key] = result.size();
            result.push_back(row);
        }
    }
    if (bytes >= uint64_t{row_bytes} * height * 3 / 4) return std::nullopt;
    return result;
}
} // namespace VideoCommon
