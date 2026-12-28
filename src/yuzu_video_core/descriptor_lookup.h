// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "yuzu_video_core/address_types.h"
#include <cstdint>
#include "yuzu_shader_recompiler/shader_info.h"

namespace VideoCommon {

/// Compact subset of Shader::Info retained after native pipeline creation for draw/dispatch-time
/// descriptor binding, without inline small/static_vector padding or compile-only metadata.
struct CompactStageInfo {
    std::vector<Shader::StorageBufferDescriptor> storage_buffers_descriptors;
    std::vector<Shader::TextureBufferDescriptor> texture_buffer_descriptors;
    std::vector<Shader::ImageBufferDescriptor> image_buffer_descriptors;
    std::vector<Shader::TextureDescriptor> texture_descriptors;
    std::vector<Shader::ImageDescriptor> image_descriptors;
    std::vector<Shader::PointerTableDescriptor> pointer_table_descriptors;
    uint32_t constant_buffer_mask{};
    uint32_t runtime_sampler_count{};
    uint32_t input_attachment_mask{};
    uint32_t write_tracking_slots{};
    uint32_t runtime_image_write_mask_words{};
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
        uint32_t size;
        const uint8_t* span;
        mutable GPUVAddr cached_page_gpu = ~GPUVAddr{0};
        mutable const uint8_t* cached_page_ptr{};
        uint32_t Read(uint32_t offset) const {
            if (span && offset <= size - sizeof(uint32_t)) {
                uint32_t value;
                std::memcpy(&value, span + offset, sizeof(value));
                return value;
            }
            if constexpr (requires(const Memory& m, GPUVAddr a) {
                              { m.GetPointer(a) } -> std::convertible_to<const uint8_t*>;
                          }) {
                const GPUVAddr gpu_addr = address + offset;
                const uint32_t page_offset = static_cast<uint32_t>(gpu_addr & 0xFFFU);
                if (page_offset <= 4096U - sizeof(uint32_t)) {
                    const GPUVAddr page_addr = gpu_addr & ~GPUVAddr{0xFFFU};
                    if (page_addr != cached_page_gpu) {
                        cached_page_gpu = page_addr;
                        cached_page_ptr = memory->GetPointer(page_addr);
                    }
                    if (cached_page_ptr) {
                        uint32_t value;
                        std::memcpy(&value, cached_page_ptr + page_offset, sizeof(value));
                        return value;
                    }
                }
            }
            return memory->template Read<uint32_t>(address + offset);
        }
    };

    // Prepare once per descriptor array. A fragmented bank takes the scalar path directly,
    // without repeating bank/size/span queries for every array element.
    template <typename Memory>
    BoundBuffer<Memory> Bind(Memory& memory, uint32_t bank, GPUVAddr address, uint32_t size, uint32_t count) {
        const uint8_t* span{};
        if (count >= 4 && bank < NumBanks && size >= sizeof(uint32_t)) {
            const uint32_t bit = 1U << bank;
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
    [[nodiscard]] uint32_t ReadWord(Memory& memory, uint32_t bank, GPUVAddr address, uint32_t size, uint32_t offset,
                               PageLookup&& lookup_host_page) {
        if (bank < NumBanks) [[likely]] {
            const uint32_t bit = 1U << bank;
            if ((queried_banks & bit) != 0 && spans[bank] != nullptr &&
                size >= sizeof(uint32_t) && offset <= size - sizeof(uint32_t)) {
                uint32_t value;
                std::memcpy(&value, spans[bank] + offset, sizeof(value));
                return value;
            }
            const GPUVAddr gpu_addr = address + offset;
            const uint32_t page_offset = static_cast<uint32_t>(gpu_addr & 0xFFFU);
            if (page_offset <= 4096U - sizeof(uint32_t)) [[likely]] {
                const GPUVAddr page_addr = gpu_addr & ~GPUVAddr{0xFFFU};
                if ((page_cached_banks & bit) == 0 || page_gpus[bank] != page_addr) {
                    page_gpus[bank] = page_addr;
                    const uint8_t* ptr = lookup_host_page(bank, address, offset);
                    if (ptr == nullptr) {
                        if constexpr (requires(const Memory& m, GPUVAddr a) {
                                          { m.GetPointer(a) } -> std::convertible_to<const uint8_t*>;
                                      }) {
                            ptr = memory.GetPointer(page_addr);
                        }
                    }
                    page_ptrs[bank] = ptr;
                    page_cached_banks |= bit;
                }
                if (page_ptrs[bank] != nullptr) [[likely]] {
                    uint32_t value;
                    std::memcpy(&value, page_ptrs[bank] + page_offset, sizeof(value));
                    return value;
                }
            }
        }
        return memory.template Read<uint32_t>(address + offset);
    }

    template <typename Memory>
    [[nodiscard]] uint32_t ReadWord(Memory& memory, uint32_t bank, GPUVAddr address, uint32_t size,
                               uint32_t offset) {
        return ReadWord(memory, bank, address, size, offset,
                        [](uint32_t, GPUVAddr, uint32_t) noexcept -> const uint8_t* { return nullptr; });
    }

    template <typename Memory>
    uint32_t Read(Memory& memory, uint32_t bank, GPUVAddr address, uint32_t size, uint32_t offset, uint32_t count) {
        if (count < 4) {
            return ReadWord(memory, bank, address, size, offset);
        }
        return Bind(memory, bank, address, size, count).Read(offset);
    }

private:
    static_assert(NumBanks <= 32);
    std::array<const uint8_t*, NumBanks> spans;    // Only read after its queried bit is set.
    std::array<GPUVAddr, NumBanks> page_gpus; // Only read after its page_cached bit is set.
    std::array<const uint8_t*, NumBanks> page_ptrs;
    uint32_t queried_banks{};
    uint32_t page_cached_banks{};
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
        indices.fill(std::numeric_limits<uint32_t>::max());
    }

    bool Enabled() const noexcept { return enabled; }

    template <typename Lookup>
    Value Get(uint32_t index, Lookup&& lookup) {
        if (!enabled || index == std::numeric_limits<uint32_t>::max()) {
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
    uint32_t consecutive_misses{}, cooldown{};
    bool enabled{true};
    std::array<uint32_t, NumSlots> indices{};
    std::array<Value, NumSlots> values{};
};

} // namespace VideoCommon
