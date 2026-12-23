#pragma once

#include "yuzu_common/common_types.h"

enum class AudioEngine : u32
{
    Auto = 0,
    Cubeb,
    Sdl2,
    Null,
};
