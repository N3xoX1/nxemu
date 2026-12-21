// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "yuzu_common/common_types.h"

namespace Vulkan::vk {

void OnBufferDestroyed(VkBuffer buffer);

class Exception : public std::exception {
public:
    explicit Exception(VkResult result_) : result{result_} {}

    VkResult result;
};

class Buffer {
public:
    Buffer() = default;
    Buffer(VkBuffer handle_, std::span<u8> mapped_) : handle{handle_}, mapped{mapped_} {}

    Buffer(Buffer&& other) noexcept
        : handle{std::exchange(other.handle, VK_NULL_HANDLE)}, mapped{other.mapped} {}

    Buffer& operator=(Buffer&& other) noexcept {
        Release();
        handle = std::exchange(other.handle, VK_NULL_HANDLE);
        mapped = other.mapped;
        return *this;
    }

    ~Buffer() {
        Release();
    }

    VkBuffer operator*() const noexcept {
        return handle;
    }

    explicit operator bool() const noexcept {
        return handle != VK_NULL_HANDLE;
    }

    std::span<u8> Mapped() const noexcept {
        return mapped;
    }

    void SetObjectNameEXT(const char*) const {}

private:
    void Release() {
        if (handle != VK_NULL_HANDLE) {
            OnBufferDestroyed(std::exchange(handle, VK_NULL_HANDLE));
        }
    }

    VkBuffer handle = VK_NULL_HANDLE;
    std::span<u8> mapped;
};

} // namespace Vulkan::vk
