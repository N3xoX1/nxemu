// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <map>
#include <mutex>
#include <optional>

#include <cstdint>
#include "core/hle/service/switch2/native_image_layout.h"

namespace Service::Switch2 {

// Native memory and images the gsv client creates; vi2 presents the images.
struct NativeObjects {
    struct Memory {
        uint64_t size{};
        uint64_t address{};
    };

    struct Image {
        uint32_t memory{};
        std::array<uint32_t, 16> preference{};
        uint64_t size{};
        uint32_t count{1};
        uint64_t offset{};
        bool is_decoder{};
    };

    struct ImageLocation {
        std::array<uint32_t, 16> preference;
        uint64_t offset;
        uint64_t address;
        bool is_decoder;
    };

    // nn::gs::sdk::CalculateNativeImageHandle(pool, i) is pool + i.
    std::optional<ImageLocation> Locate(uint32_t handle) const {
        auto image = images.upper_bound(handle);
        if (image == images.begin()) {
            return std::nullopt;
        }
        --image;
        if (handle - image->first >= image->second.count) {
            return std::nullopt;
        }
        const uint64_t offset = image->second.offset + (handle - image->first) * image->second.size;
        const auto memory = memories.find(image->second.memory);
        const uint64_t address = memory != memories.end() ? memory->second.address : 0;
        return ImageLocation{image->second.preference, offset, address, image->second.is_decoder};
    }

    std::mutex mutex;
    // Held while a video decoder writes a frame to an image
    std::mutex decoder_write_mutex;
    std::map<uint32_t, Memory> memories;
    std::map<uint32_t, Image> images;
    uint32_t next_memory{1};
    uint32_t next_image{1};
};

} // namespace Service::Switch2
