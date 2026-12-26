// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <utility>

#include <boost/container/small_vector.hpp>

#include "yuzu_common/common_funcs.h"
#include "yuzu_video_core/address_types.h"
#include <cstdint>

namespace VideoCommon::RareReadbacks {

// When readback waits are skipped, a download's pages are not read protected: a CPU read sees the
// guest memory as it was until the copy lands. A range the GPU also copied back in the last few
// frames is read at most that many frames late, and recovers. A range copied back only now may be
// read once (Pikmin 4 reads its exposure at scene load) and its stale value stays. Such ranges
// keep the read protection so the read waits.
using Ranges = boost::container::small_vector<std::pair<DAddr, uint64_t>, 4>;

// Appends to rare the ranges with a page not copied back in the last few frames, and returns their
// total size. Every page of every range is checked and marked as copied back now.
LTO_NOINLINE uint64_t CollectRare(std::span<const std::pair<DAddr, uint64_t>> ranges, Ranges& rare) noexcept;

// Called once per presented frame.
LTO_NOINLINE void TickFrame() noexcept;

} // namespace VideoCommon::RareReadbacks
