#pragma once
#include <cstdint>

// The frequency of the host's arm64 counter (CNTFRQ_EL0), 0 on other hosts.
uint32_t HostCounterFrequency();
