
// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <bitset>
#include <span>

#include "common/bit_field.h"
#include <cstdint>

#include "core/hle/kernel/svc_types.h"
#include "core/hle/result.h"

namespace Kernel {

class KProcessPageTable;
class KernelCore;

class KCapabilities {
public:
    constexpr explicit KCapabilities() = default;

    Result InitializeForKip(std::span<const uint32_t> kern_caps, KProcessPageTable* page_table);
    Result InitializeForUser(std::span<const uint32_t> user_caps, KProcessPageTable* page_table);

    static Result CheckCapabilities(KernelCore& kernel, std::span<const uint32_t> user_caps);

    constexpr uint64_t GetCoreMask() const {
        return m_core_mask;
    }

    constexpr uint64_t GetPhysicalCoreMask() const {
        return m_phys_core_mask;
    }

    constexpr uint64_t GetPriorityMask() const {
        return m_priority_mask;
    }

    constexpr int32_t GetHandleTableSize() const {
        return m_handle_table_size;
    }

    constexpr const Svc::SvcAccessFlagSet& GetSvcPermissions() const {
        return m_svc_access_flags;
    }

    constexpr bool IsPermittedSvc(uint32_t id) const {
        return (id < m_svc_access_flags.size()) && m_svc_access_flags[id];
    }

    constexpr bool IsPermittedInterrupt(uint32_t id) const {
        return (id < m_irq_access_flags.size()) && m_irq_access_flags[id];
    }

    constexpr bool IsPermittedDebug() const {
        return DebugFlags{m_debug_capabilities}.allow_debug.Value() != 0;
    }

    constexpr bool CanForceDebug() const {
        return DebugFlags{m_debug_capabilities}.force_debug.Value() != 0;
    }

    constexpr uint32_t GetIntendedKernelMajorVersion() const {
        return KernelVersion{m_intended_kernel_version}.major_version;
    }

    constexpr uint32_t GetIntendedKernelMinorVersion() const {
        return KernelVersion{m_intended_kernel_version}.minor_version;
    }

private:
    static constexpr size_t InterruptIdCount = 0x400;
    using InterruptFlagSet = std::bitset<InterruptIdCount>;

    enum class CapabilityType : uint32_t {
        CorePriority = (1U << 3) - 1,
        SyscallMask = (1U << 4) - 1,
        MapRange = (1U << 6) - 1,
        MapIoPage = (1U << 7) - 1,
        MapRegion = (1U << 10) - 1,
        InterruptPair = (1U << 11) - 1,
        ProgramType = (1U << 13) - 1,
        KernelVersion = (1U << 14) - 1,
        HandleTable = (1U << 15) - 1,
        DebugFlags = (1U << 16) - 1,

        Invalid = 0U,
        Padding = ~0U,
    };

    using RawCapabilityValue = uint32_t;

    static constexpr CapabilityType GetCapabilityType(const RawCapabilityValue value) {
        return static_cast<CapabilityType>((~value & (value + 1)) - 1);
    }

    static constexpr uint32_t GetCapabilityFlag(CapabilityType type) {
        return static_cast<uint32_t>(type) + 1;
    }

    template <CapabilityType Type>
    static constexpr inline uint32_t CapabilityFlag = static_cast<uint32_t>(Type) + 1;

    template <CapabilityType Type>
    static constexpr inline uint32_t CapabilityId = std::countr_zero(CapabilityFlag<Type>);

    union CorePriority {
        static_assert(CapabilityId<CapabilityType::CorePriority> + 1 == 4);

        RawCapabilityValue raw;
        BitField<0, 4, CapabilityType> id;
        BitField<4, 6, uint32_t> lowest_thread_priority;
        BitField<10, 6, uint32_t> highest_thread_priority;
        BitField<16, 8, uint32_t> minimum_core_id;
        BitField<24, 8, uint32_t> maximum_core_id;
    };

    union SyscallMask {
        static_assert(CapabilityId<CapabilityType::SyscallMask> + 1 == 5);

        RawCapabilityValue raw;
        BitField<0, 5, CapabilityType> id;
        BitField<5, 24, uint32_t> mask;
        BitField<29, 3, uint32_t> index;
    };

    // #undef MESOSPHERE_ENABLE_LARGE_PHYSICAL_ADDRESS_CAPABILITIES
    static constexpr uint64_t PhysicalMapAllowedMask = (1ULL << 36) - 1;

    union MapRange {
        static_assert(CapabilityId<CapabilityType::MapRange> + 1 == 7);

        RawCapabilityValue raw;
        BitField<0, 7, CapabilityType> id;
        BitField<7, 24, uint32_t> address;
        BitField<31, 1, uint32_t> read_only;
    };

    union MapRangeSize {
        static_assert(CapabilityId<CapabilityType::MapRange> + 1 == 7);

        RawCapabilityValue raw;
        BitField<0, 7, CapabilityType> id;
        BitField<7, 20, uint32_t> pages;
        BitField<27, 4, uint32_t> reserved;
        BitField<31, 1, uint32_t> normal;
    };

    union MapIoPage {
        static_assert(CapabilityId<CapabilityType::MapIoPage> + 1 == 8);

        RawCapabilityValue raw;
        BitField<0, 8, CapabilityType> id;
        BitField<8, 24, uint32_t> address;
    };

    enum class RegionType : uint32_t {
        NoMapping = 0,
        KernelTraceBuffer = 1,
        OnMemoryBootImage = 2,
        DTB = 3,
    };

    union MapRegion {
        static_assert(CapabilityId<CapabilityType::MapRegion> + 1 == 11);

        RawCapabilityValue raw;
        BitField<0, 11, CapabilityType> id;
        BitField<11, 6, RegionType> region0;
        BitField<17, 1, uint32_t> read_only0;
        BitField<18, 6, RegionType> region1;
        BitField<24, 1, uint32_t> read_only1;
        BitField<25, 6, RegionType> region2;
        BitField<31, 1, uint32_t> read_only2;
    };

    union InterruptPair {
        static_assert(CapabilityId<CapabilityType::InterruptPair> + 1 == 12);

        RawCapabilityValue raw;
        BitField<0, 12, CapabilityType> id;
        BitField<12, 10, uint32_t> interrupt_id0;
        BitField<22, 10, uint32_t> interrupt_id1;
    };

    union ProgramType {
        static_assert(CapabilityId<CapabilityType::ProgramType> + 1 == 14);

        RawCapabilityValue raw;
        BitField<0, 14, CapabilityType> id;
        BitField<14, 3, uint32_t> type;
        BitField<17, 15, uint32_t> reserved;
    };

    union KernelVersion {
        static_assert(CapabilityId<CapabilityType::KernelVersion> + 1 == 15);

        RawCapabilityValue raw;
        BitField<0, 15, CapabilityType> id;
        BitField<15, 4, uint32_t> minor_version;
        BitField<19, 13, uint32_t> major_version;
    };

    union HandleTable {
        static_assert(CapabilityId<CapabilityType::HandleTable> + 1 == 16);

        RawCapabilityValue raw;
        BitField<0, 16, CapabilityType> id;
        BitField<16, 10, uint32_t> size;
        BitField<26, 6, uint32_t> reserved;
    };

    union DebugFlags {
        static_assert(CapabilityId<CapabilityType::DebugFlags> + 1 == 17);

        RawCapabilityValue raw;
        BitField<0, 17, CapabilityType> id;
        BitField<17, 1, uint32_t> allow_debug;
        BitField<18, 1, uint32_t> force_debug;
        BitField<19, 13, uint32_t> reserved;
    };

    static_assert(sizeof(CorePriority) == 4);
    static_assert(sizeof(SyscallMask) == 4);
    static_assert(sizeof(MapRange) == 4);
    static_assert(sizeof(MapRangeSize) == 4);
    static_assert(sizeof(MapIoPage) == 4);
    static_assert(sizeof(MapRegion) == 4);
    static_assert(sizeof(InterruptPair) == 4);
    static_assert(sizeof(ProgramType) == 4);
    static_assert(sizeof(KernelVersion) == 4);
    static_assert(sizeof(HandleTable) == 4);
    static_assert(sizeof(DebugFlags) == 4);

    static constexpr uint32_t InitializeOnceFlags =
        CapabilityFlag<CapabilityType::CorePriority> | CapabilityFlag<CapabilityType::ProgramType> |
        CapabilityFlag<CapabilityType::KernelVersion> |
        CapabilityFlag<CapabilityType::HandleTable> | CapabilityFlag<CapabilityType::DebugFlags>;

    static const uint32_t PaddingInterruptId = 0x3FF;
    static_assert(PaddingInterruptId < InterruptIdCount);

private:
    constexpr bool SetSvcAllowed(uint32_t id) {
        if (id < m_svc_access_flags.size()) [[likely]] {
            m_svc_access_flags[id] = true;
            return true;
        } else {
            return false;
        }
    }

    constexpr bool SetInterruptPermitted(uint32_t id) {
        if (id < m_irq_access_flags.size()) [[likely]] {
            m_irq_access_flags[id] = true;
            return true;
        } else {
            return false;
        }
    }

    Result SetCorePriorityCapability(const uint32_t cap);
    Result SetSyscallMaskCapability(const uint32_t cap, uint32_t& set_svc);
    Result MapRange_(const uint32_t cap, const uint32_t size_cap, KProcessPageTable* page_table);
    Result MapIoPage_(const uint32_t cap, KProcessPageTable* page_table);
    Result MapRegion_(const uint32_t cap, KProcessPageTable* page_table);
    Result SetInterruptPairCapability(const uint32_t cap);
    Result SetProgramTypeCapability(const uint32_t cap);
    Result SetKernelVersionCapability(const uint32_t cap);
    Result SetHandleTableCapability(const uint32_t cap);
    Result SetDebugFlagsCapability(const uint32_t cap);

    template <typename F>
    static Result ProcessMapRegionCapability(const uint32_t cap, F f);
    static Result CheckMapRegion(KernelCore& kernel, const uint32_t cap);

    Result SetCapability(const uint32_t cap, uint32_t& set_flags, uint32_t& set_svc,
                         KProcessPageTable* page_table);
    Result SetCapabilities(std::span<const uint32_t> caps, KProcessPageTable* page_table);

private:
    Svc::SvcAccessFlagSet m_svc_access_flags{};
    InterruptFlagSet m_irq_access_flags{};
    uint64_t m_core_mask{};
    uint64_t m_phys_core_mask{};
    uint64_t m_priority_mask{};
    uint32_t m_debug_capabilities{};
    int32_t m_handle_table_size{};
    uint32_t m_intended_kernel_version{};
    uint32_t m_program_type{};
};

} // namespace Kernel
