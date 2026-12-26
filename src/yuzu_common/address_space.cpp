// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu_common/address_space.inc"

namespace Common {

template class Common::FlatAllocator<uint32_t, 0, 32>;

}
