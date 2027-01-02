#pragma once

#include <cstdint>

constexpr uint32_t MaxCoreCount = 4;

// The Cortex-A57 has 4 watchpoints.
constexpr uint32_t WatchpointCount = 4;

// The rate of CNTPCT_EL0.
constexpr uint32_t CounterFrequency = 19'200'000;
