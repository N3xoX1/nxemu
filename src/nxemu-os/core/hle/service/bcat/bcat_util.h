// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <span>

#include "common/cityhash.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/logging/log.h"

#include "core/hle/service/bcat/bcat_result.h"
#include "core/hle/service/bcat/bcat_types.h"

namespace Service::BCAT {

// A name is the bytes before its first NUL, which must be in the array. It must be non-empty and
// only contain numbers, letters, underscores and a hyphen if directory or a period if file. Games
// may leave stale bytes after the NUL, so those bytes are not checked.
constexpr Result VerifyNameValidInternal(std::array<char, 0x20> name, char match_char) {
    const auto end = std::find(name.begin(), name.end(), '\0');
    const bool bad_chars = std::any_of(name.begin(), end, [match_char](char c) {
        return !std::isalnum(static_cast<u8>(c)) && c != '_' && c != match_char;
    });
    if (end == name.begin() || end == name.end() || bad_chars) {
        LOG_ERROR(Service_BCAT, "Name passed was invalid!");
        return ResultInvalidArgument;
    }

    return ResultSuccess;
}

constexpr Result VerifyNameValidDir(DirectoryName name) {
    return VerifyNameValidInternal(name, '-');
}

constexpr Result VerifyNameValidFile(FileName name) {
    return VerifyNameValidInternal(name, '.');
}

inline BcatDigest DigestBytes(std::span<const u8> bytes) {
    const auto hash = Common::CityHash128(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    BcatDigest digest{};
    std::memcpy(digest.data(), hash.data(), digest.size());
    return digest;
}

} // namespace Service::BCAT
