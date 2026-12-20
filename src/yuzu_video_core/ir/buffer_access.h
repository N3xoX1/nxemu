// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace VideoCommon::IR {

// Byte ranges are relative to the resolved buffer. Compare only within the
// same allocation and mapping lifetime. Unknown ranges never prove independence.
struct BufferAccess {
    enum class Mode : std::uint8_t { Read, Write };
    std::uint64_t offset;
    std::uint64_t size;
    Mode mode;

    [[nodiscard]] constexpr bool Valid() const noexcept {
        return Fits(std::numeric_limits<std::uint64_t>::max());
    }

    [[nodiscard]] constexpr bool Fits(std::uint64_t capacity) const noexcept {
        return size != 0 && offset <= capacity && size <= capacity - offset;
    }

    // A transfer can touch a larger range than the binding that requested it.
    // Clamp the last page without rounding the upper bound past UINT64_MAX.
    [[nodiscard]] constexpr BufferAccess CoveringPages(std::uint64_t page_size,
                                                       std::uint64_t capacity) const noexcept {
        if (page_size == 0 || !Fits(capacity)) {
            return {0, 0, mode};
        }
        const std::uint64_t first = offset - offset % page_size;
        const std::uint64_t last = offset + size - 1;
        const std::uint64_t page = last - last % page_size;
        const std::uint64_t end = capacity - page < page_size ? capacity : page + page_size;
        return {first, end - first, mode};
    }

    [[nodiscard]] constexpr bool Conflicts(BufferAccess next) const noexcept {
        if (!Valid() || !next.Valid()) {
            return true;
        }
        return (mode == Mode::Write || next.mode == Mode::Write) &&
               offset < next.offset + next.size && next.offset < offset + size;
    }
};

// Uploads replace entire dirty pages even when the shader reads only part of one.
// An invalid range must fall back to the normal cache synchronization path.
[[nodiscard]] constexpr BufferAccess UniformUpload(std::uint64_t offset, std::uint64_t size,
                                                   std::uint64_t page_size,
                                                   std::uint64_t capacity) noexcept {
    return BufferAccess{offset, size, BufferAccess::Mode::Write}.CoveringPages(page_size, capacity);
}

struct BufferCopy {
    std::uint64_t src_offset;
    std::uint64_t dst_offset;
    std::size_t size;

    [[nodiscard]] constexpr BufferAccess Source() const noexcept {
        return {src_offset, size, BufferAccess::Mode::Read};
    }
    [[nodiscard]] constexpr BufferAccess Destination() const noexcept {
        return {dst_offset, size, BufferAccess::Mode::Write};
    }
};

} // namespace VideoCommon::IR
