// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "nxemu-audio/common/common.h"
#include "yuzu_common/common_types.h"
#include "nxemu-audio/renderer/fixed_point.h"

namespace AudioCore::Renderer {
// sample_rate_ratio is input samples read per output sample, e.g. 32000/48000.
void Resample(std::span<s32> output, std::span<const s16> input,
              const Common::FixedPoint<49, 15>& sample_rate_ratio,
              Common::FixedPoint<49, 15>& fraction, u32 samples_to_write, SrcQuality src_quality);

} // namespace AudioCore::Renderer
