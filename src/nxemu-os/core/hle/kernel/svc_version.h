// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/bit_field.h"
#include <cstdint>
#include "common/literals.h"

namespace Kernel::Svc {

constexpr inline uint32_t ConvertToSvcMajorVersion(uint32_t sdk) {
    return sdk + 4;
}
constexpr inline uint32_t ConvertToSdkMajorVersion(uint32_t svc) {
    return svc - 4;
}

constexpr inline uint32_t ConvertToSvcMinorVersion(uint32_t sdk) {
    return sdk;
}
constexpr inline uint32_t ConvertToSdkMinorVersion(uint32_t svc) {
    return svc;
}

union KernelVersion {
    uint32_t value;
    BitField<0, 4, uint32_t> minor_version;
    BitField<4, 13, uint32_t> major_version;
};

constexpr inline uint32_t EncodeKernelVersion(uint32_t major, uint32_t minor) {
    return decltype(KernelVersion::minor_version)::FormatValue(minor) |
           decltype(KernelVersion::major_version)::FormatValue(major);
}

constexpr inline uint32_t GetKernelMajorVersion(uint32_t encoded) {
    return decltype(KernelVersion::major_version)::ExtractValue(encoded);
}

constexpr inline uint32_t GetKernelMinorVersion(uint32_t encoded) {
    return decltype(KernelVersion::minor_version)::ExtractValue(encoded);
}

// Nintendo doesn't support programs targeting SVC versions < 3.0.
constexpr inline uint32_t RequiredKernelMajorVersion = 3;
constexpr inline uint32_t RequiredKernelMinorVersion = 0;
constexpr inline uint32_t RequiredKernelVersion =
    EncodeKernelVersion(RequiredKernelMajorVersion, RequiredKernelMinorVersion);

// This is the highest SVC version supported, to be updated on new kernel releases.
// NOTE: Official kernel versions have SVC major = SDK major + 4, SVC minor = SDK minor.
constexpr inline uint32_t SupportedKernelMajorVersion = ConvertToSvcMajorVersion(15);
constexpr inline uint32_t SupportedKernelMinorVersion = ConvertToSvcMinorVersion(3);
constexpr inline uint32_t SupportedKernelVersion =
    EncodeKernelVersion(SupportedKernelMajorVersion, SupportedKernelMinorVersion);

} // namespace Kernel::Svc
