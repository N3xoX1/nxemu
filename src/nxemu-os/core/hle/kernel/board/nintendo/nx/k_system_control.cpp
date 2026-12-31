// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <random>
#include <string_view>

#include "os_settings.h"
#include "common/literals.h"
#include <cstdint>
#include "common/random_seed.h"
#include "core/hle/kernel/board/nintendo/nx/k_system_control.h"
#include "core/hle/kernel/board/nintendo/nx/secure_monitor.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_trace.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc_results.h"
#include <nxemu-core/settings/identifiers.h>

extern IModuleSettings * g_settings;

namespace Kernel::Board::Nintendo::Nx {

namespace impl {

using namespace Common::Literals;

constexpr const std::size_t RequiredNonSecureSystemMemorySizeVi = 0x2280 * 4_KiB;
constexpr const std::size_t RequiredNonSecureSystemMemorySizeViFatal = 0x200 * 4_KiB;
constexpr const std::size_t RequiredNonSecureSystemMemorySizeNvservices = 0x704 * 4_KiB;
constexpr const std::size_t RequiredNonSecureSystemMemorySizeMisc = 0x80 * 4_KiB;

} // namespace impl

constexpr const std::size_t RequiredNonSecureSystemMemorySize =
    impl::RequiredNonSecureSystemMemorySizeVi + impl::RequiredNonSecureSystemMemorySizeNvservices +
    impl::RequiredNonSecureSystemMemorySizeMisc;

constexpr const std::size_t RequiredNonSecureSystemMemorySizeWithFatal =
    RequiredNonSecureSystemMemorySize + impl::RequiredNonSecureSystemMemorySizeViFatal;

constexpr const std::size_t SecureAlignment = 128_KiB;

// The graphics services back GPU-only memory from outside the application's share
constexpr const std::size_t Switch2GraphicsMemorySize = 2_GiB;

namespace {

using namespace Common::Literals;

// The kernel memory is laid out before the process exists, so this goes by the launched title's ID.
bool IsSwitch2Title() {
    return std::string_view{g_settings->GetString(NXCoreSetting::GameTitleId)}.starts_with("04");
}

uint32_t GetMemorySizeForInit() {
    if (IsSwitch2Title()) {
        return Smc::MemorySize_12GB;
    }
    switch (osSettings.memory_layout_mode) {
    case MemoryLayout::Memory_4Gb:
        return Smc::MemorySize_4GB;
    case MemoryLayout::Memory_6Gb:
        return Smc::MemorySize_6GB;
    case MemoryLayout::Memory_8Gb:
        return Smc::MemorySize_8GB;
    }
    return Smc::MemorySize_4GB;
}

Smc::MemoryArrangement GetMemoryArrangeForInit() {
    if (IsSwitch2Title()) {
        return Smc::MemoryArrangement_12GB;
    }
    switch (osSettings.memory_layout_mode) {
    case MemoryLayout::Memory_4Gb:
        return Smc::MemoryArrangement_4GB;
    case MemoryLayout::Memory_6Gb:
        return Smc::MemoryArrangement_6GB;
    case MemoryLayout::Memory_8Gb:
        return Smc::MemoryArrangement_8GB;
    }
    return Smc::MemoryArrangement_4GB;
}
} // namespace

size_t KSystemControl::Init::GetRealMemorySize() {
    return GetIntendedMemorySize();
}


// Initialization.
size_t KSystemControl::Init::GetIntendedMemorySize() {
    const size_t margin = GetHostPageMemoryMargin();
    switch (GetMemorySizeForInit()) {
    case Smc::MemorySize_4GB:
    default: // All invalid modes should go to 4GB.
        return 4_GiB + margin;
    case Smc::MemorySize_6GB:
        return 6_GiB + margin;
    case Smc::MemorySize_8GB:
        return 8_GiB + margin;
    case Smc::MemorySize_12GB:
        return 12_GiB + Switch2GraphicsMemorySize + margin;
    }
}

size_t KSystemControl::Init::GetHostPageMemoryMargin() {
    // Hosts with larger pages back each host page of physical memory mappings with its own
    // block. The extra pages come from this margin, which is not part of any process limit.
    return KMemoryManager::GuestPagesPerHostPage() > 1 ? 256_MiB : 0;
}

KPhysicalAddress KSystemControl::Init::GetKernelPhysicalBaseAddress(KPhysicalAddress base_address) {
    const size_t real_dram_size = KSystemControl::Init::GetRealMemorySize();
    const size_t intended_dram_size = KSystemControl::Init::GetIntendedMemorySize();
    if (intended_dram_size * 2 < real_dram_size) {
        return base_address;
    } else {
        return base_address + ((real_dram_size - intended_dram_size) / 2);
    }
}

bool KSystemControl::Init::ShouldIncreaseThreadResourceLimit() {
    return true;
}

std::size_t KSystemControl::Init::GetApplicationPoolSize() {
    // Get the base pool size.
    const size_t base_pool_size = []() -> size_t {
        switch (GetMemoryArrangeForInit()) {
        case Smc::MemoryArrangement_4GB:
        default:
            return 3285_MiB;
        case Smc::MemoryArrangement_4GBForAppletDev:
            return 2048_MiB;
        case Smc::MemoryArrangement_4GBForSystemDev:
            return 3285_MiB;
        case Smc::MemoryArrangement_6GB:
            return 4916_MiB;
        case Smc::MemoryArrangement_6GBForAppletDev:
            return 3285_MiB;
        case Smc::MemoryArrangement_8GB:
            // Real kernel sets this to 4916_MiB. We are not debugging applets.
            return 6547_MiB;
        case Smc::MemoryArrangement_12GB:
            return 9809_MiB;
        }
    }();

    // Return (possibly) adjusted size.
    return base_pool_size + GetHostPageMemoryMargin();
}

size_t KSystemControl::Init::GetAppletPoolSize() {
    // Get the base pool size.
    const size_t base_pool_size = []() -> size_t {
        switch (GetMemoryArrangeForInit()) {
        case Smc::MemoryArrangement_4GB:
        default:
            return 507_MiB;
        case Smc::MemoryArrangement_4GBForAppletDev:
            return 1554_MiB;
        case Smc::MemoryArrangement_4GBForSystemDev:
            return 448_MiB;
        case Smc::MemoryArrangement_6GB:
            return 562_MiB;
        case Smc::MemoryArrangement_6GBForAppletDev:
            return 2193_MiB;
        case Smc::MemoryArrangement_8GB:
            //! Real kernel sets this to 2193_MiB. We are not debugging applets.
            return 562_MiB;
        case Smc::MemoryArrangement_12GB:
            return 562_MiB;
        }
    }();

    // Return (possibly) adjusted size.
    constexpr size_t ExtraSystemMemoryForAtmosphere = 33_MiB;
    return base_pool_size - ExtraSystemMemoryForAtmosphere - KTraceBufferSize;
}

size_t KSystemControl::Init::GetMinimumNonSecureSystemPoolSize() {
    // Verify that our minimum is at least as large as Nintendo's.
    constexpr size_t MinimumSizeWithFatal = RequiredNonSecureSystemMemorySizeWithFatal;
    static_assert(MinimumSizeWithFatal >= 0x2C04000);

    constexpr size_t MinimumSizeWithoutFatal = RequiredNonSecureSystemMemorySize;
    static_assert(MinimumSizeWithoutFatal >= 0x2A00000);

    return MinimumSizeWithFatal;
}

namespace {
template <typename F>
uint64_t GenerateUniformRange(uint64_t min, uint64_t max, F f) {
    // Handle the case where the difference is too large to represent.
    if (max == std::numeric_limits<uint64_t>::max() && min == std::numeric_limits<uint64_t>::min()) {
        return f();
    }

    // Iterate until we get a value in range.
    const uint64_t range_size = ((max + 1) - min);
    const uint64_t effective_max = (std::numeric_limits<uint64_t>::max() / range_size) * range_size;
    while (true) {
        if (const uint64_t rnd = f(); rnd < effective_max) {
            return min + (rnd % range_size);
        }
    }
}

} // Anonymous namespace

uint64_t KSystemControl::GenerateRandomU64() {
    // Seeding an engine from std::random_device on each call made every value the same when the
    // device is deterministic, and the ASLR search that retries until a candidate fits never ended
    uint64_t value;
    do {
        value = Common::RandomU64();
    } while (value == 0);
    return value;
}

uint64_t KSystemControl::GenerateRandomRange(uint64_t min, uint64_t max) {
    return GenerateUniformRange(min, max, GenerateRandomU64);
}

size_t KSystemControl::CalculateRequiredSecureMemorySize(size_t size,
                                                         [[maybe_unused]] uint32_t pool) {
    // The real kernel charges nothing for applets: their secure memory is a region reserved
    // at boot. Here it comes from the applet pool, so it counts against the process limit
    // like the secure memory of the other pools.
    return size;
}

Result KSystemControl::AllocateSecureMemory(KernelCore& kernel, KVirtualAddress* out, size_t size,
                                            uint32_t pool) {
    // The real kernel hands applets a region reserved at boot. Here the applet's
    // secure memory comes from the applet pool instead; it is freed when the
    // applet exits, so applets can be launched again.

    // Ensure the size is aligned.
    const size_t alignment =
        (pool == static_cast<uint32_t>(KMemoryManager::Pool::System) ? PageSize : SecureAlignment);
    R_UNLESS(Common::IsAligned(size, alignment), ResultInvalidSize);

    // Allocate the memory.
    const size_t num_pages = size / PageSize;
    const KPhysicalAddress paddr = kernel.MemoryManager().AllocateAndOpenContinuous(
        num_pages, alignment / PageSize,
        KMemoryManager::EncodeOption(static_cast<KMemoryManager::Pool>(pool),
                                     KMemoryManager::Direction::FromFront));
    R_UNLESS(paddr != 0, ResultOutOfMemory);

    // Ensure we don't leak references to the memory on error.
    ON_RESULT_FAILURE {
        kernel.MemoryManager().Close(paddr, num_pages);
    };

    // We succeeded.
    *out = KPageTable::GetHeapVirtualAddress(kernel, paddr);
    R_SUCCEED();
}

void KSystemControl::FreeSecureMemory(KernelCore& kernel, KVirtualAddress address, size_t size,
                                      uint32_t pool) {
    // Applet secure memory comes from the applet pool, see AllocateSecureMemory.

    // Ensure the size is aligned.
    const size_t alignment =
        (pool == static_cast<uint32_t>(KMemoryManager::Pool::System) ? PageSize : SecureAlignment);
    ASSERT(Common::IsAligned(address.GetValue(), alignment));
    ASSERT(Common::IsAligned(size, alignment));

    // Close the secure region's pages.
    kernel.MemoryManager().Close(KPageTable::GetHeapPhysicalAddress(kernel, address),
                                 size / PageSize);
}

// Insecure Memory.
KResourceLimit* KSystemControl::GetInsecureMemoryResourceLimit(KernelCore& kernel) {
    return kernel.GetSystemResourceLimit();
}

uint32_t KSystemControl::GetInsecureMemoryPool() {
    return static_cast<uint32_t>(KMemoryManager::Pool::SystemNonSecure);
}

} // namespace Kernel::Board::Nintendo::Nx
