// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "yuzu_common/common_types.h"
#include "yuzu_shader_recompiler/shader_info.h"

namespace Vulkan {

/// Compact subset of Shader::Info retained after native pipeline creation for draw/dispatch-time
/// descriptor binding, without inline small/static_vector padding or compile-only metadata.
struct CompactStageInfo {
    std::vector<Shader::StorageBufferDescriptor> storage_buffers_descriptors;
    std::vector<Shader::TextureBufferDescriptor> texture_buffer_descriptors;
    std::vector<Shader::ImageBufferDescriptor> image_buffer_descriptors;
    std::vector<Shader::TextureDescriptor> texture_descriptors;
    std::vector<Shader::ImageDescriptor> image_descriptors;
    std::vector<Shader::PointerTableDescriptor> pointer_table_descriptors;
    u32 constant_buffer_mask{};
    u32 runtime_sampler_count{};
    u32 input_attachment_mask{};
    u32 write_tracking_slots{};
    u32 runtime_image_write_mask_words{};
    bool uses_render_area{};
    bool uses_pointer_windows{};

    CompactStageInfo() = default;
    explicit CompactStageInfo(const Shader::Info& info)
        : storage_buffers_descriptors(info.storage_buffers_descriptors.begin(),
                                      info.storage_buffers_descriptors.end()),
          texture_buffer_descriptors(info.texture_buffer_descriptors.begin(),
                                     info.texture_buffer_descriptors.end()),
          image_buffer_descriptors(info.image_buffer_descriptors.begin(),
                                   info.image_buffer_descriptors.end()),
          texture_descriptors(info.texture_descriptors.begin(), info.texture_descriptors.end()),
          image_descriptors(info.image_descriptors.begin(), info.image_descriptors.end()),
          pointer_table_descriptors(info.pointer_table_descriptors.begin(),
                                    info.pointer_table_descriptors.end()),
          constant_buffer_mask{info.constant_buffer_mask},
          runtime_sampler_count{info.runtime_sampler_count},
          input_attachment_mask{info.input_attachment_mask},
          write_tracking_slots{info.write_tracking_slots},
          runtime_image_write_mask_words{info.runtime_image_write_mask_words},
          uses_render_area{info.uses_render_area},
          uses_pointer_windows{info.uses_pointer_windows} {}
};

// Lives for one shader stage of one draw/dispatch. Never retains guest pointers across draws,
// rebindings or address-space changes. Discontiguous ranges keep the original scalar read path.
template <size_t NumBanks>
class DescriptorCbufReader {
public:
    template <typename Memory>
    struct BoundBuffer {
        Memory* memory;
        GPUVAddr address;
        u32 size;
        const u8* span;
        mutable GPUVAddr cached_page_gpu = ~GPUVAddr{0};
        mutable const u8* cached_page_ptr{};
        u32 Read(u32 offset) const {
            if (span && offset <= size - sizeof(u32)) {
                u32 value;
                std::memcpy(&value, span + offset, sizeof(value));
                return value;
            }
            if constexpr (requires(const Memory& m, GPUVAddr a) {
                              { m.GetPointer(a) } -> std::convertible_to<const u8*>;
                          }) {
                const GPUVAddr gpu_addr = address + offset;
                const u32 page_offset = static_cast<u32>(gpu_addr & 0xFFFU);
                if (page_offset <= 4096U - sizeof(u32)) {
                    const GPUVAddr page_addr = gpu_addr & ~GPUVAddr{0xFFFU};
                    if (page_addr != cached_page_gpu) {
                        cached_page_gpu = page_addr;
                        cached_page_ptr = memory->GetPointer(page_addr);
                    }
                    if (cached_page_ptr) {
                        u32 value;
                        std::memcpy(&value, cached_page_ptr + page_offset, sizeof(value));
                        return value;
                    }
                }
            }
            return memory->template Read<u32>(address + offset);
        }
    };

    // Prepare once per descriptor array. A fragmented bank takes the scalar path directly,
    // without repeating bank/size/span queries for every array element.
    template <typename Memory>
    BoundBuffer<Memory> Bind(Memory& memory, u32 bank, GPUVAddr address, u32 size, u32 count) {
        const u8* span{};
        if (count >= 4 && bank < NumBanks && size >= sizeof(u32)) {
            const u32 bit = 1U << bank;
            if ((queried_banks & bit) == 0) {
                spans[bank] = memory.GetSpan(address, size);
                queried_banks |= bit;
            }
            span = spans[bank];
        }
        return {&memory, address, size, span};
    }

    // Fast single-word read with a per-bank 4 KiB page cache so count==1 descriptors in the
    // same bank do not re-walk GPU page tables for every texture in a stage.
    template <typename Memory, typename PageLookup>
    [[nodiscard]] u32 ReadWord(Memory& memory, u32 bank, GPUVAddr address, u32 size, u32 offset,
                               PageLookup&& lookup_host_page) {
        if (bank < NumBanks) [[likely]] {
            const u32 bit = 1U << bank;
            if ((queried_banks & bit) != 0 && spans[bank] != nullptr &&
                size >= sizeof(u32) && offset <= size - sizeof(u32)) {
                u32 value;
                std::memcpy(&value, spans[bank] + offset, sizeof(value));
                return value;
            }
            const GPUVAddr gpu_addr = address + offset;
            const u32 page_offset = static_cast<u32>(gpu_addr & 0xFFFU);
            if (page_offset <= 4096U - sizeof(u32)) [[likely]] {
                const GPUVAddr page_addr = gpu_addr & ~GPUVAddr{0xFFFU};
                if ((page_cached_banks & bit) == 0 || page_gpus[bank] != page_addr) {
                    page_gpus[bank] = page_addr;
                    const u8* ptr = lookup_host_page(bank, address, offset);
                    if (ptr == nullptr) {
                        if constexpr (requires(const Memory& m, GPUVAddr a) {
                                          { m.GetPointer(a) } -> std::convertible_to<const u8*>;
                                      }) {
                            ptr = memory.GetPointer(page_addr);
                        }
                    }
                    page_ptrs[bank] = ptr;
                    page_cached_banks |= bit;
                }
                if (page_ptrs[bank] != nullptr) [[likely]] {
                    u32 value;
                    std::memcpy(&value, page_ptrs[bank] + page_offset, sizeof(value));
                    return value;
                }
            }
        }
        return memory.template Read<u32>(address + offset);
    }

    template <typename Memory>
    [[nodiscard]] u32 ReadWord(Memory& memory, u32 bank, GPUVAddr address, u32 size,
                               u32 offset) {
        return ReadWord(memory, bank, address, size, offset,
                        [](u32, GPUVAddr, u32) noexcept -> const u8* { return nullptr; });
    }

    template <typename Memory>
    u32 Read(Memory& memory, u32 bank, GPUVAddr address, u32 size, u32 offset, u32 count) {
        if (count < 4) {
            return ReadWord(memory, bank, address, size, offset);
        }
        return Bind(memory, bank, address, size, count).Read(offset);
    }

private:
    static_assert(NumBanks <= 32);
    std::array<const u8*, NumBanks> spans;    // Only read after its queried bit is set.
    std::array<GPUVAddr, NumBanks> page_gpus; // Only read after its page_cached bit is set.
    std::array<const u8*, NumBanks> page_ptrs;
    u32 queried_banks{};
    u32 page_cached_banks{};
};

// Reset after synchronizing descriptor tables, before each draw/dispatch. Caches lookups only
// within that operation, so pool modifications and sampler rebindings always remain visible.
template <typename Value, size_t NumSlots = 256>
class DrawDescriptorCache {
public:
    DrawDescriptorCache() { Reset(); }

    void Reset() {
        consecutive_misses = 0;
        enabled = cooldown == 0;
        if (!enabled) {
            --cooldown;
            return;
        }
        indices.fill(std::numeric_limits<u32>::max());
    }

    bool Enabled() const noexcept { return enabled; }

    template <typename Lookup>
    Value Get(u32 index, Lookup&& lookup) {
        if (!enabled || index == std::numeric_limits<u32>::max()) {
            return lookup(index);
        }
        const size_t slot = index & (NumSlots - 1);
        if (indices[slot] != index) {
            values[slot] = lookup(index);
            indices[slot] = index;
            if (++consecutive_misses >= 64) {
                // Correctness is unchanged: bypass useless caching and probe again later.
                enabled = false;
                cooldown = 16;
            }
        } else {
            consecutive_misses = 0;
        }
        return values[slot];
    }

private:
    static_assert(NumSlots != 0 && (NumSlots & (NumSlots - 1)) == 0);
    u32 consecutive_misses{}, cooldown{};
    bool enabled{true};
    std::array<u32, NumSlots> indices{};
    std::array<Value, NumSlots> values{};
};

} // namespace Vulkan
