#pragma once

#include "dynarmic/interface/A64/arch_features.h"
#include <nxemu-module-spec/cpu.h>

Dynarmic::A64::ArchFeature ArchFeaturesOf(CpuModel model);
