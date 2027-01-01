// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include "common/polyfill_thread.h"

#include <cstdint>

namespace Common {
class StateArchive;
}

namespace Tegra {

namespace Host1x {

class Host1x;
class Nvdec;

class Control {
public:
    enum class Method : uint32_t {
        WaitSyncpt = 0x8,
        LoadSyncptPayload32 = 0x4e,
        WaitSyncpt32 = 0x50,
    };

    explicit Control(Host1x& host1x, std::stop_token stop = {});
    ~Control();

    /// Writes the method into the state, Invoke Execute() if encountered
    void ProcessMethod(Method method, uint32_t argument);

    void Serialize(Common::StateArchive& ar);

private:
    /// For Host1x, execute is waiting on a syncpoint previously written into the state
    void Execute(uint32_t data);

    std::stop_token stop;
    uint32_t syncpoint_value{};
    Host1x& host1x;
};

} // namespace Host1x

} // namespace Tegra
