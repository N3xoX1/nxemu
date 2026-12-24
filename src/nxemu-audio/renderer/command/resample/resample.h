// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>

#include "nxemu-audio/common/common.h"
#include "nxemu-audio/renderer/fixed_point.h"

// sample_rate_ratio is input samples read per output sample, e.g. 32000/48000.
void Resample(std::span<int32_t> output, std::span<const int16_t> input, const Common::FixedPoint<49, 15> & sample_rate_ratio, Common::FixedPoint<49, 15> & fraction, uint32_t samples_to_write, SrcQuality src_quality);
