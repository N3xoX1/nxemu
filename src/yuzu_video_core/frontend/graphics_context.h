// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "yuzu_common/dynamic_library.h"

namespace Core::Frontend {

class GraphicsContext {
public:
    virtual ~GraphicsContext() = default;

    /// Only Android supplies its own driver
    virtual std::shared_ptr<Common::DynamicLibrary> GetDriverLibrary() {
        return {};
    }
};

} // namespace Core::Frontend
