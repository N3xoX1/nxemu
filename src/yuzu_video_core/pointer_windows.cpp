// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <span>

#include "common/alignment.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/pointer_windows.h"

namespace VideoCommon {
namespace {
// A table holds at most this many bytes of pointers
constexpr uint32_t MAX_TABLE_SIZE = 0x10000;
// Bytes assumed reachable past each pointer: the fields of the record it points to
constexpr uint64_t ACCESS_SIZE = 0x100;
constexpr uint64_t MAX_WINDOW_SIZE = 4ULL << 20;
} // Anonymous namespace

namespace {
/// Calls `visit(table_addr, num_entries)` for each pointer table of the draw's stages whose whole
/// range lies in the GPU address space
template <typename Visit>
void ForEachTable(const Tegra::MemoryManager& gpu_memory,
                  const Tegra::Engines::Maxwell3D& maxwell3d,
                  const PointerWindowBuilder::StageTables& tables, Visit&& visit) {
    for (size_t stage = 0; stage < tables.size(); ++stage) {
        const std::array<Tegra::Engines::ConstBufferInfo,
                         Tegra::Engines::Maxwell3D::Regs::MaxConstBuffers>& cbufs{
            maxwell3d.state.shader_stages[stage].const_buffers};
        for (const Shader::PointerTableDescriptor& table : tables[stage]) {
            const Tegra::Engines::ConstBufferInfo& cbuf{cbufs[table.cbuf_index]};
            if (!cbuf.enabled) {
                continue;
            }
            // A storage buffer descriptor: the table's address and size
            const GPUVAddr descriptor_addr{cbuf.address + table.cbuf_offset};
            if (!gpu_memory.IsWithinGPUAddressRange(descriptor_addr) ||
                !gpu_memory.IsWithinGPUAddressRange(descriptor_addr + 11)) {
                continue;
            }
            const GPUVAddr table_addr{gpu_memory.Read<uint64_t>(descriptor_addr)};
            const uint32_t table_size{
                (std::min)(gpu_memory.Read<uint32_t>(descriptor_addr + 8), MAX_TABLE_SIZE)};
            const size_t num_entries{table_size / sizeof(uint64_t)};
            // The read must stay inside the address space: the page walk past its end is not
            // checked. table_addr is below 2^40 here, so the end cannot wrap.
            if (table_addr == 0 || num_entries == 0 ||
                !gpu_memory.IsWithinGPUAddressRange(table_addr) ||
                !gpu_memory.IsWithinGPUAddressRange(table_addr + num_entries * sizeof(uint64_t) - 1)) {
                continue;
            }
            visit(table_addr, num_entries);
        }
    }
}
} // Anonymous namespace

void PointerWindowBuilder::Build(const Tegra::MemoryManager& gpu_memory,
                                 const Tegra::Engines::Maxwell3D& maxwell3d,
                                 const StageTables& tables, uint32_t alignment, PointerWindows& out) {
    const uint64_t generation{gpu_memory.MappingGeneration()};
    // A draw whose tables and mappings match the previous build reuses its windows. The tables
    // are compared in guest memory, without copying them.
    if (last_valid && last_memory == &gpu_memory && last_generation == generation &&
        last_alignment == alignment) {
        size_t cursor{};
        bool same{true};
        ForEachTable(gpu_memory, maxwell3d, tables, [&](GPUVAddr table_addr, size_t num_entries) {
            if (!same) {
                return;
            }
            if (cursor + 2 + num_entries > last_raw.size() || last_raw[cursor] != table_addr ||
                last_raw[cursor + 1] != num_entries ||
                !gpu_memory.MatchesBlockUnsafe(
                    table_addr,
                    std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&last_raw[cursor + 2]),
                                        num_entries * sizeof(uint64_t)))) {
                same = false;
                return;
            }
            cursor += 2 + num_entries;
        });
        if (same && cursor == last_raw.size()) {
            out = last_out;
            return;
        }
    }
    // The raw tables, each after its address and entry count
    raw.clear();
    ForEachTable(gpu_memory, maxwell3d, tables, [&](GPUVAddr table_addr, size_t num_entries) {
        const size_t begin{raw.size()};
        raw.resize(begin + 2 + num_entries);
        raw[begin] = table_addr;
        raw[begin + 1] = num_entries;
        gpu_memory.ReadBlockUnsafe(table_addr, raw.data() + begin + 2, num_entries * sizeof(uint64_t));
    });

    pointers.clear();
    for (size_t index = 0; index < raw.size();) {
        const size_t num_entries{static_cast<size_t>(raw[index + 1])};
        for (size_t entry = index + 2; entry < index + 2 + num_entries; ++entry) {
            const uint64_t pointer{raw[entry]};
            // GPU virtual addresses are 40 bits wide
            if (pointer != 0 && (pointer >> 40) == 0 && gpu_memory.GpuToCpuAddress(pointer)) {
                pointers.push_back(pointer);
            }
        }
        index += 2 + num_entries;
    }
    std::ranges::sort(pointers);
    pointers.erase(std::ranges::unique(pointers).begin(), pointers.end());

    const auto contiguous{[&gpu_memory](GPUVAddr begin, GPUVAddr end) {
        return gpu_memory.MaxContinuousRange(begin, end - begin) == end - begin;
    }};
    // As few windows as fit: tight windows first, bridging gaps of 64 KiB, then 1 MiB, then
    // 4 MiB only when the pointers do not fit otherwise
    static constexpr std::array<uint64_t, 3> MAX_GAPS{0x10000, 1ULL << 20, MAX_WINDOW_SIZE};
    std::array<PointerWindowRange, Shader::NUM_POINTER_WINDOWS> windows{};
    bool fits{};
    for (const uint64_t max_gap : MAX_GAPS) {
        windows = {};
        size_t num_windows{};
        fits = true;
        for (const GPUVAddr pointer : pointers) {
            const GPUVAddr access_end{pointer + ACCESS_SIZE};
            if (num_windows > 0) {
                PointerWindowRange& window{windows[num_windows - 1]};
                const GPUVAddr window_end{window.gpu_addr + window.size};
                if (pointer <= window_end + max_gap &&
                    access_end - window.gpu_addr <= MAX_WINDOW_SIZE &&
                    contiguous(window_end - 1, access_end)) {
                    window.size =
                        static_cast<uint32_t>(std::max(window_end, access_end) - window.gpu_addr);
                    continue;
                }
            }
            if (num_windows == windows.size()) {
                fits = false;
                break;
            }
            const uint64_t max_len{gpu_memory.MaxContinuousRange(pointer, ACCESS_SIZE)};
            if (max_len == 0) {
                continue;
            }
            windows[num_windows++] = {.gpu_addr = pointer, .size = static_cast<uint32_t>(max_len)};
        }
        if (fits) {
            break;
        }
    }
    if (!fits) {
        static std::atomic<bool> warned{};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(HW_GPU, "Pointers do not fit in {} storage buffer windows, the accesses "
                                "through the others are dropped",
                        windows.size());
        }
    }
    // Aligned the way the buffer caches bind a storage buffer, so the shaders search exactly
    // the bound range
    out = {};
    for (size_t index = 0; index < windows.size(); ++index) {
        if (windows[index].size == 0) {
            continue;
        }
        const GPUVAddr base{Common::AlignDown(windows[index].gpu_addr, alignment)};
        const uint32_t size{static_cast<uint32_t>(windows[index].gpu_addr - base) + windows[index].size};
        if (!gpu_memory.GpuToCpuAddress(base) || !contiguous(base, base + size)) {
            continue;
        }
        out.ranges[index] = {.gpu_addr = base, .size = size};
        uint32_t* const words{&out.words[index * Shader::Backend::SPIRV::NUM_POINTER_WINDOW_WORDS]};
        words[0] = static_cast<uint32_t>(base);
        words[1] = static_cast<uint32_t>(base >> 32);
        words[2] = size;
    }
    last_valid = true;
    last_memory = &gpu_memory;
    last_generation = generation;
    last_alignment = alignment;
    last_raw.swap(raw);
    last_out = out;
}

} // namespace VideoCommon
