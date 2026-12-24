#pragma once

#include <cstdint>

enum class AudioEngine : uint32_t
{
    Auto = 0,
    Cubeb,
    Sdl2,
    Null,
};
