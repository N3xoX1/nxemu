// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Vulkan {

class Device {
public:
    bool HasDebuggingToolAttached() const {
        return false;
    }

    bool IsExtTransformFeedbackSupported() const {
        return false;
    }

    bool IsIntegrated() const {
        return is_integrated;
    }

    bool is_integrated = false;
};

} // namespace Vulkan
