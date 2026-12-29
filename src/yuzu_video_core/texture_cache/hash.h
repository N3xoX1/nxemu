// SPDX-FileCopyrightText: 2015 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

namespace Common {

template <typename T>
struct IdentityHash {
    [[nodiscard]] size_t operator()(T value) const noexcept {
        return static_cast<size_t>(value);
    }
};

} // namespace Common
