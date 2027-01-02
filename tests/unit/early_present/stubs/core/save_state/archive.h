// SPDX-FileCopyrightText: Copyright 2026 nxemu contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace SaveState {

class Archive {
public:
    bool IsLoading() const {
        return true;
    }
    template <typename... Ts>
    void operator()(Ts&...) {}
};

} // namespace SaveState
