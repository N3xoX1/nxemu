// SPDX-FileCopyrightText: Copyright 2026 NXEmu Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>

#define ASSERT(condition)               \
    do                                  \
    {                                   \
        if (!(condition)) std::abort(); \
    } while (0)
