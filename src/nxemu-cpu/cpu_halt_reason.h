#pragma once

#include <nxemu-module-spec/cpu.h>

constexpr bool HasHaltReason(CpuHaltReason reasons, CpuHaltReason reason)
{
    return (static_cast<uint32_t>(reasons) & static_cast<uint32_t>(reason)) != 0;
}
