// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

using GPUVAddr = uint64_t; // GPU virtual address; MemoryManager translates it to a DAddr
using DAddr = uint64_t;    // device (SMMU) address; the caches and the rasterizer work in it
