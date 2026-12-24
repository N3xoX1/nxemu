#include "cpu_model.h"

using Dynarmic::A64::ArchFeature;

// Cortex-A78C TRM r0p2 ID_AA64ISAR0_EL1.Atomic = 2, ID_AA64ISAR1_EL1.LRCPC = 2, APA = 3 and
// ID_AA64MMFR2_EL1.AT = 1. The Cortex-A57 is Armv8.0-A.
ArchFeature ArchFeaturesOf(CpuModel model)
{
    switch (model)
    {
    case CpuModel::CortexA57:
        return Dynarmic::A64::no_arch_features;
    case CpuModel::CortexA78C:
        return ArchFeature::LSE | ArchFeature::LSE2 | ArchFeature::LRCPC | ArchFeature::PAuth;
    case CpuModel::Max:
        break;
    }
    return Dynarmic::A64::all_arch_features;
}
