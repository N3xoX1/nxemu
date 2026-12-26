// SPDX-FileCopyrightText: Copyright 2026 NXEmu Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Vulkan {

/// A Vulkan API version, encoded as VK_MAKE_API_VERSION(0, major, minor, 0)
constexpr uint32_t MakeApiVersion(uint32_t major, uint32_t minor) {
    return (major << 22U) | (minor << 12U);
}

/// The newest SPIR-V version a device takes. Vulkan 1.2 and 1.3 take SPIR-V 1.5 and 1.6 in core,
/// whether or not the device still lists VK_KHR_spirv_1_4; below them only that extension
/// raises Vulkan 1.1 above SPIR-V 1.3.
constexpr uint32_t SupportedSpirvVersion(uint32_t api_version, bool has_spirv_1_4) {
    if (api_version >= MakeApiVersion(1, 3)) {
        return 0x00010600U;
    }
    if (api_version >= MakeApiVersion(1, 2)) {
        return 0x00010500U;
    }
    if (has_spirv_1_4) {
        return 0x00010400U;
    }
    return 0x00010300U;
}

} // namespace Vulkan
