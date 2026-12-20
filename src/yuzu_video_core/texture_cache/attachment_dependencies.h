// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace VideoCommon {

// A pass has at most one writer per attachment slot. Retain IDs, never pointers
// into the movable view pool. The filter only rejects impossible matches.
template <typename ViewId, std::size_t Capacity>
struct AttachmentDependencies {
    std::array<ViewId, Capacity> targets{};
    std::size_t count{};
    std::uint64_t candidates{};

    void Invalidate() noexcept {
        valid = false;
    }

    bool Reuse(std::uint64_t images, std::uint64_t views) const noexcept {
        return valid && images == image_epoch && views == view_epoch;
    }

    void Reset(std::uint64_t images, std::uint64_t views, bool cacheable) noexcept {
        count = 0;
        candidates = 0;
        image_epoch = images;
        view_epoch = views;
        valid = cacheable;
    }

    void Include(std::uint32_t image) noexcept {
        candidates |= Bit(image);
    }

    bool MayRead(std::uint32_t image) const noexcept {
        return (candidates & Bit(image)) != 0;
    }

private:
    static constexpr std::uint64_t Bit(std::uint32_t image) noexcept {
        return std::uint64_t{1} << (image & 63U);
    }

    std::uint64_t image_epoch{};
    std::uint64_t view_epoch{};
    bool valid{};
};

} // namespace VideoCommon
