// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <vector>

#include "common/asserts.h"
#include <cstdint>
#include "yuzu_common/logging/log.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/system_archive/system_archive.h"
#include "core/hle/kernel/physical_memory.h"
#include "core/hle/service/ns/platform_service_manager.h"

namespace Service::NS {

struct FontRegion {
    uint32_t offset;
    uint32_t size;
};

// The below data is specific to shared font data dumped from Switch on f/w 2.2
// Virtual address and offsets/sizes likely will vary by dump
[[maybe_unused]] constexpr uint64_t SHARED_FONT_MEM_VADDR{0x00000009d3016000ULL};
constexpr uint32_t EXPECTED_RESULT{0x7f9a0218}; // What we expect the decrypted bfttf first 4 bytes to be
constexpr uint32_t EXPECTED_MAGIC{0x36f81a1e};  // What we expect the encrypted bfttf first 4 bytes to be
constexpr uint64_t SHARED_FONT_MEM_SIZE{0x1100000};
constexpr FontRegion EMPTY_REGION{0, 0};

static void DecryptSharedFont(const std::vector<uint32_t>& input, Kernel::PhysicalMemory& output,
                              std::size_t& offset) {
    ASSERT_MSG(offset + (input.size() * sizeof(uint32_t)) < SHARED_FONT_MEM_SIZE,
               "Shared fonts exceeds 17mb!");
    ASSERT_MSG(input[0] == EXPECTED_MAGIC, "Failed to derive key, unexpected magic number");

    const uint32_t KEY = input[0] ^ EXPECTED_RESULT; // Derive key using an inverse xor
    std::vector<uint32_t> transformed_font(input.size());
    // TODO(ogniK): Figure out a better way to do this
    std::transform(input.begin(), input.end(), transformed_font.begin(),
                   [&KEY](uint32_t font_data) { return Common::swap32(font_data ^ KEY); });
    transformed_font[1] = Common::swap32(transformed_font[1]) ^ KEY; // "re-encrypt" the size
    std::memcpy(output.data() + offset, transformed_font.data(),
                transformed_font.size() * sizeof(uint32_t));
    offset += transformed_font.size() * sizeof(uint32_t);
}

void DecryptSharedFontToTTF(const std::vector<uint32_t>& input, std::vector<uint8_t>& output) {
    ASSERT_MSG(input[0] == EXPECTED_MAGIC, "Failed to derive key, unexpected magic number");

    if (input.size() < 2) {
        LOG_ERROR(Service_NS, "Input font is empty");
        return;
    }

    const uint32_t KEY = input[0] ^ EXPECTED_RESULT; // Derive key using an inverse xor
    std::vector<uint32_t> transformed_font(input.size());
    // TODO(ogniK): Figure out a better way to do this
    std::transform(input.begin(), input.end(), transformed_font.begin(),
                   [&KEY](uint32_t font_data) { return Common::swap32(font_data ^ KEY); });
    std::memcpy(output.data(), transformed_font.data() + 2,
                (transformed_font.size() - 2) * sizeof(uint32_t));
}

void EncryptSharedFont(const std::vector<uint32_t>& input, std::vector<uint8_t>& output,
                       std::size_t& offset) {
    ASSERT_MSG(offset + (input.size() * sizeof(uint32_t)) < SHARED_FONT_MEM_SIZE,
               "Shared fonts exceeds 17mb!");

    const uint32_t key = Common::swap32(EXPECTED_RESULT ^ EXPECTED_MAGIC);
    std::vector<uint32_t> transformed_font(input.size() + 2);
    transformed_font[0] = Common::swap32(EXPECTED_MAGIC);
    transformed_font[1] = Common::swap32(static_cast<uint32_t>(input.size() * sizeof(uint32_t))) ^ key;
    std::transform(input.begin(), input.end(), transformed_font.begin() + 2,
                   [key](uint32_t in) { return in ^ key; });
    std::memcpy(output.data() + offset, transformed_font.data(),
                transformed_font.size() * sizeof(uint32_t));
    offset += transformed_font.size() * sizeof(uint32_t);
}

// Helper function to make BuildSharedFontsRawRegions a bit nicer
static uint32_t GetU32Swapped(const uint8_t* data) {
    uint32_t value;
    std::memcpy(&value, data, sizeof(value));
    return Common::swap32(value);
}

} // namespace Service::NS
