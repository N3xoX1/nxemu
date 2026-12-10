#pragma once

#include <cstdint>
#include <string>

struct TouchscreenInput {
    bool enabled{};
    std::string device;

    uint32_t finger{};
    uint32_t diameter_x{};
    uint32_t diameter_y{};
    uint32_t rotation_angle{};
};
