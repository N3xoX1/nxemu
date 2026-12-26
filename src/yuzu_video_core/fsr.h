// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/bit_cast.h"
#include <cstdint>
#include "nxemu-core/video/sharpening_strength.h"

namespace FSR {
// Reimplementations of the constant generating functions in ffx_fsr1.h
// GCC generated a lot of warnings when using the official header.
void FsrEasuConOffset(uint32_t con0[4], uint32_t con1[4], uint32_t con2[4], uint32_t con3[4],
                      float inputViewportInPixelsX, float inputViewportInPixelsY,
                      float inputSizeInPixelsX, float inputSizeInPixelsY, float outputSizeInPixelsX,
                      float outputSizeInPixelsY, float inputOffsetInPixelsX, float inputOffsetInPixelsY);

void FsrRcasCon(uint32_t* con, float sharpness);
inline void FsrRcasConFromStrength(uint32_t* con, SharpeningStrength strength) {
    FsrRcasCon(con, strength.RcasAttenuationStops());
}

} // namespace FSR
