// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include "yuzu_common/assert_format.h"
#include "yuzu_common/logging/log.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/devices/ioctl_serialization.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl_gpu.h"
#include "core/hle/service/nvdrv/devices/switch2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"

namespace Service::Nvidia::Devices {

namespace {
void ApplySwitch2CharacteristicsTail(std::span<uint8_t> characteristics);
}

nvhost_ctrl_gpu::nvhost_ctrl_gpu(Core::System& system_, EventInterface& events_interface_,
                                 NvCore::Container& core_)
    : nvdevice{system_}, events_interface{events_interface_}, core{core_} {
    error_notifier_event = events_interface.CreateEvent("CtrlGpuErrorNotifier");
    unknown_event = events_interface.CreateEvent("CtrlGpuUnknownEvent");
}
nvhost_ctrl_gpu::~nvhost_ctrl_gpu() {
    events_interface.FreeEvent(error_notifier_event);
    events_interface.FreeEvent(unknown_event);
}

NvResult nvhost_ctrl_gpu::Ioctl1(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                                 std::span<uint8_t> output) {
    switch (command.group) {
    case 'G':
        switch (command.cmd) {
        case 0x1:
            return WrapFixed(this, &nvhost_ctrl_gpu::ZCullGetCtxSize, input, output);
        case 0x2:
            return WrapFixed(this, &nvhost_ctrl_gpu::ZCullGetInfo, input, output);
        case 0x3:
            return WrapFixed(this, &nvhost_ctrl_gpu::ZBCSetTable, input, output);
        case 0x4:
            return WrapFixed(this, &nvhost_ctrl_gpu::ZBCQueryTable, input, output);
        case 0x5:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetCharacteristics1, input, output);
        case 0x6:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetTPCMasks1, input, output);
        case 0x7:
            return WrapFixed(this, &nvhost_ctrl_gpu::FlushL2, input, output);
        case 0x12:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetNumVsms, input, output);
        case 0x13:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetVsmsMapping, input, output);
        case 0x14:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetActiveSlotMask, input, output);
        case 0x1c:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetGpuTime, input, output);
        default:
            break;
        }
        break;
    }
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_ctrl_gpu::Ioctl2(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                                 std::span<const uint8_t> inline_input, std::span<uint8_t> output) {
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_ctrl_gpu::Ioctl3(DeviceFD fd, Ioctl command, std::span<const uint8_t> input,
                                 std::span<uint8_t> output, std::span<uint8_t> inline_output) {
    switch (command.group) {
    case 'G':
        switch (command.cmd) {
        case 0x5: {
            const NvResult result = WrapFixedInlOut(this, &nvhost_ctrl_gpu::GetCharacteristics3,
                                                    input, output, inline_output);
            if (switch2_client) {
                ApplySwitch2CharacteristicsTail(inline_output);
            }
            return result;
        }
        case 0x6:
            return WrapFixedInlOut(this, &nvhost_ctrl_gpu::GetTPCMasks3, input, output,
                                   inline_output);
        case 0x12:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetNumVsms, input, output);
        case 0x13:
            return WrapFixed(this, &nvhost_ctrl_gpu::GetVsmsMapping, input, output);
        case 0x1F:
            if (switch2_client) {
                return GetEngineInfo(input, output, inline_output);
            }
            break;
        default:
            break;
        }
        break;
    default:
        break;
    }
    if (switch2_client) {
        return EchoSwitch2Ioctl("nvhost-ctrl-gpu", command, {}, output, inline_output);
    }
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

// nvgpu GET_ENGINE_INFO: args {uint32_t buf_size, uint32_t reserved, uint64_t buf_addr}, items written to the inline
// output. NvRm picks the channel runlist from this list.
NvResult nvhost_ctrl_gpu::GetEngineInfo(std::span<const uint8_t> input, std::span<uint8_t> output,
                                        std::span<uint8_t> inline_output) {
    struct EngineInfo {
        uint32_t engine_id;
        uint32_t engine_instance;
        int32_t runlist_id;
        uint32_t reserved;
    };
    constexpr uint32_t ENGINE_GRAPHICS = 0;
    constexpr uint32_t ENGINE_ASYNC_COPY = 2;
    static constexpr std::array<EngineInfo, 2> engines{{
        {ENGINE_GRAPHICS, 0, 0, 0},
        {ENGINE_ASYNC_COPY, 0, 1, 0},
    }};
    constexpr uint32_t needed = static_cast<uint32_t>(sizeof(engines));

    uint32_t buf_size{};
    std::memcpy(&buf_size, input.data(), std::min(input.size(), sizeof(buf_size)));
    if (buf_size >= needed && inline_output.size() >= needed) {
        std::memcpy(inline_output.data(), engines.data(), needed);
    }
    std::ranges::fill(output, uint8_t{0});
    std::copy_n(input.begin(), std::min(input.size(), output.size()), output.begin());
    std::memcpy(output.data(), &needed, std::min(output.size(), sizeof(needed)));
    return NvResult::Success;
}

void nvhost_ctrl_gpu::OnOpen(NvCore::SessionId session_id, DeviceFD fd) {
    switch2_client = core.IsSwitch2Session(session_id);
}
void nvhost_ctrl_gpu::OnClose(DeviceFD fd) {}

namespace {

// Switch 2 NvRm only accepts Ampere chip 0x17E for NVN, and NVN2 only returns its engine class table
// for SM 0x808. Its 0xD0-byte layout keeps nine int16_t interface versions at 0x70..0x80 (Switch 1's
// max_fbps_count..max_tex_per_tpc), which must be at least 6 for some features.
template <typename Characteristics>
void ApplySwitch2Characteristics(Characteristics& params) {
    constexpr uint64_t SWITCH2_CHARACTERISTICS_SIZE = 0xD0;
    constexpr uint64_t SUPPORTS_TSG = 1ULL << 8;
    constexpr uint64_t SUPPORTS_TSG_SUBCONTEXTS = 1ULL << 22;
    constexpr uint64_t SUPPORTS_SYNCPOINT_PAGE = 1ULL << 26;
    constexpr uint64_t SUPPORTS_MAPPING_MODIFY = 1ULL << 34;
    constexpr uint64_t SUPPORTS_REMAP = 1ULL << 35;
    constexpr uint64_t SUPPORTS_2D_3D_COMPUTE_I2M_ZBC = 0x1FULL << 40;
    constexpr int16_t INTERFACE_VERSION = 0x40;

    auto& gc = params.gc;
    gc.arch = 0x170;
    gc.impl = 0xE;
    gc.num_tpc_per_gpc = 0x6;
    gc.sm_arch_sm_version = 0x808;
    gc.sm_arch_spa_version = 0x808;
    gc.threed_class = 0xC797;
    gc.compute_class = 0xC7C0;
    gc.gpfifo_class = 0xC56F;
    gc.dma_copy_class = 0xC7B5;
    gc.chipname = 0x6631306167; // "ga10f"
    gc.flags |= SUPPORTS_TSG | SUPPORTS_TSG_SUBCONTEXTS | SUPPORTS_SYNCPOINT_PAGE |
                SUPPORTS_MAPPING_MODIFY | SUPPORTS_REMAP | SUPPORTS_2D_3D_COMPUTE_I2M_ZBC;

    auto* const raw = reinterpret_cast<uint8_t*>(&gc);
    for (size_t offset = 0x70; offset <= 0x80; offset += sizeof(INTERFACE_VERSION)) {
        std::memcpy(raw + offset, &INTERFACE_VERSION, sizeof(INTERFACE_VERSION));
    }
    params.gpu_characteristics_buf_size = SWITCH2_CHARACTERISTICS_SIZE;
}

// NvRm sizes each TSG's subcontext allocator from here; with one subcontext a second NVN queue gets no
// command memory.
void ApplySwitch2CharacteristicsTail(std::span<uint8_t> characteristics) {
    constexpr size_t MAX_SUBCONTEXTS_OFFSET = 0xB4;
    constexpr uint32_t MAX_SUBCONTEXTS = 64;
    if (characteristics.size() >= MAX_SUBCONTEXTS_OFFSET + sizeof(MAX_SUBCONTEXTS)) {
        std::memcpy(characteristics.data() + MAX_SUBCONTEXTS_OFFSET, &MAX_SUBCONTEXTS,
                    sizeof(MAX_SUBCONTEXTS));
    }
}

} // namespace

NvResult nvhost_ctrl_gpu::GetCharacteristics1(IoctlCharacteristics& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    params.gc.arch = 0x120;
    params.gc.impl = 0xb;
    params.gc.rev = 0xa1;
    params.gc.num_gpc = 0x1;
    params.gc.l2_cache_size = 0x40000;
    params.gc.on_board_video_memory_size = 0x0;
    params.gc.num_tpc_per_gpc = 0x2;
    params.gc.bus_type = 0x20;
    params.gc.big_page_size = 0x20000;
    params.gc.compression_page_size = 0x20000;
    params.gc.pde_coverage_bit_count = 0x1B;
    params.gc.available_big_page_sizes = 0x30000;
    params.gc.gpc_mask = 0x1;
    params.gc.sm_arch_sm_version = 0x503;
    params.gc.sm_arch_spa_version = 0x503;
    params.gc.sm_arch_warp_count = 0x80;
    params.gc.gpu_va_bit_count = 0x28;
    params.gc.reserved = 0x0;
    params.gc.flags = 0x55;
    params.gc.twod_class = 0x902D;
    params.gc.threed_class = 0xB197;
    params.gc.compute_class = 0xB1C0;
    params.gc.gpfifo_class = 0xB06F;
    params.gc.inline_to_memory_class = 0xA140;
    params.gc.dma_copy_class = 0xB0B5;
    params.gc.max_fbps_count = 0x1;
    params.gc.fbp_en_mask = 0x0;
    params.gc.max_ltc_per_fbp = 0x2;
    params.gc.max_lts_per_ltc = 0x1;
    params.gc.max_tex_per_tpc = 0x0;
    params.gc.max_gpc_count = 0x1;
    params.gc.rop_l2_en_mask_0 = 0x21D70;
    params.gc.rop_l2_en_mask_1 = 0x0;
    params.gc.chipname = 0x6230326D67;
    params.gc.gr_compbit_store_base_hw = 0x0;
    params.gpu_characteristics_buf_size = 0xA0;
    params.gpu_characteristics_buf_addr = 0xdeadbeef; // Cannot be 0 (UNUSED)
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::GetCharacteristics3(
    IoctlCharacteristics& params, std::span<IoctlGpuCharacteristics> gpu_characteristics) {
    LOG_DEBUG(Service_NVDRV, "called");

    params.gc.arch = 0x120;
    params.gc.impl = 0xb;
    params.gc.rev = 0xa1;
    params.gc.num_gpc = 0x1;
    params.gc.l2_cache_size = 0x40000;
    params.gc.on_board_video_memory_size = 0x0;
    params.gc.num_tpc_per_gpc = 0x2;
    params.gc.bus_type = 0x20;
    params.gc.big_page_size = 0x20000;
    params.gc.compression_page_size = 0x20000;
    params.gc.pde_coverage_bit_count = 0x1B;
    params.gc.available_big_page_sizes = 0x30000;
    params.gc.gpc_mask = 0x1;
    params.gc.sm_arch_sm_version = 0x503;
    params.gc.sm_arch_spa_version = 0x503;
    params.gc.sm_arch_warp_count = 0x80;
    params.gc.gpu_va_bit_count = 0x28;
    params.gc.reserved = 0x0;
    params.gc.flags = 0x55;
    params.gc.twod_class = 0x902D;
    params.gc.threed_class = 0xB197;
    params.gc.compute_class = 0xB1C0;
    params.gc.gpfifo_class = 0xB06F;
    params.gc.inline_to_memory_class = 0xA140;
    params.gc.dma_copy_class = 0xB0B5;
    params.gc.max_fbps_count = 0x1;
    params.gc.fbp_en_mask = 0x0;
    params.gc.max_ltc_per_fbp = 0x2;
    params.gc.max_lts_per_ltc = 0x1;
    params.gc.max_tex_per_tpc = 0x0;
    params.gc.max_gpc_count = 0x1;
    params.gc.rop_l2_en_mask_0 = 0x21D70;
    params.gc.rop_l2_en_mask_1 = 0x0;
    params.gc.chipname = 0x6230326D67;
    params.gc.gr_compbit_store_base_hw = 0x0;
    params.gpu_characteristics_buf_size = 0xA0;
    params.gpu_characteristics_buf_addr = 0xdeadbeef; // Cannot be 0 (UNUSED)
    if (switch2_client) {
        ApplySwitch2Characteristics(params);
    }
    if (!gpu_characteristics.empty()) {
        gpu_characteristics.front() = params.gc;
    }
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::GetTPCMasks1(IoctlGpuGetTpcMasksArgs& params) {
    LOG_DEBUG(Service_NVDRV, "called, mask_buffer_size=0x{:X}", params.mask_buffer_size);
    if (params.mask_buffer_size != 0) {
        params.tcp_mask = 3;
    }
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::GetTPCMasks3(IoctlGpuGetTpcMasksArgs& params, std::span<uint32_t> tpc_mask) {
    LOG_DEBUG(Service_NVDRV, "called, mask_buffer_size=0x{:X}", params.mask_buffer_size);
    if (params.mask_buffer_size != 0) {
        params.tcp_mask = 3;
    }
    if (!tpc_mask.empty()) {
        tpc_mask.front() = params.tcp_mask;
    }
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::GetNumVsms(IoctlNumVsms& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    params.num_vsms = 2;
    params.reserved = 0;
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::GetVsmsMapping(IoctlVsmsMapping& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    params.sm0_gpc_index = 0;
    params.sm0_tpc_index = 0;
    params.sm1_gpc_index = 0;
    params.sm1_tpc_index = 1;
    params.reserved = 0;
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::GetActiveSlotMask(IoctlActiveSlotMask& params) {
    LOG_DEBUG(Service_NVDRV, "called");

    params.slot = 0x07;
    params.mask = 0x01;
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::ZCullGetCtxSize(IoctlZcullGetCtxSize& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    params.size = 0x1;
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::ZCullGetInfo(IoctlNvgpuGpuZcullGetInfoArgs& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    params.width_align_pixels = 0x20;
    params.height_align_pixels = 0x20;
    params.pixel_squares_by_aliquots = 0x400;
    params.aliquot_total = 0x800;
    params.region_byte_multiplier = 0x20;
    params.region_header_size = 0x20;
    params.subregion_header_size = 0xc0;
    params.subregion_width_align_pixels = 0x20;
    params.subregion_height_align_pixels = 0x40;
    params.subregion_count = 0x10;
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::ZBCSetTable(IoctlZbcSetTable& params) {
    LOG_DEBUG(Service_NVDRV, "called, type={}, format={:#x}", params.type, params.format);

    auto& zbc = core.Zbc();
    std::scoped_lock lk{zbc.mutex};

    switch (static_cast<uint32_t>(params.type)) {
    case 1: {
        for (uint32_t i = 0; i < zbc.max_used_color_index; ++i) {
            auto& entry = zbc.color_table[i];
            if (entry.ref_cnt == 0 || entry.format != params.format ||
                !std::equal(entry.color_ds.begin(), entry.color_ds.end(), params.color_ds)) {
                continue;
            }

            if (!std::equal(entry.color_l2.begin(), entry.color_l2.end(), params.color_l2)) {
                return NvResult::BadParameter;
            }

            ++entry.ref_cnt;
            return NvResult::Success;
        }

        if (zbc.max_used_color_index >= NvCore::Container::ZbcState::TableSize) {
            return NvResult::InsufficientMemory;
        }

        auto& entry = zbc.color_table[zbc.max_used_color_index++];
        std::copy_n(params.color_ds, entry.color_ds.size(), entry.color_ds.begin());
        std::copy_n(params.color_l2, entry.color_l2.size(), entry.color_l2.begin());
        entry.format = params.format;
        entry.ref_cnt = 1;
        return NvResult::Success;
    }
    case 2: {
        for (uint32_t i = 0; i < zbc.max_used_depth_index; ++i) {
            auto& entry = zbc.depth_table[i];
            if (entry.ref_cnt != 0 && entry.depth == params.depth && entry.format == params.format) {
                ++entry.ref_cnt;
                return NvResult::Success;
            }
        }

        if (zbc.max_used_depth_index >= NvCore::Container::ZbcState::TableSize) {
            return NvResult::InsufficientMemory;
        }

        auto& entry = zbc.depth_table[zbc.max_used_depth_index++];
        entry.depth = params.depth;
        entry.format = params.format;
        entry.ref_cnt = 1;
        return NvResult::Success;
    }
    default:
        return NvResult::BadParameter;
    }
}

NvResult nvhost_ctrl_gpu::ZBCQueryTable(IoctlZbcQueryTable& params) {
    LOG_DEBUG(Service_NVDRV, "called, type={}, index={}", params.type, params.index_size);

    auto& zbc = core.Zbc();
    std::scoped_lock lk{zbc.mutex};
    const uint32_t type = params.type;
    const uint32_t index = params.index_size;

    if (type == 0) {
        params.index_size = NvCore::Container::ZbcState::TableSize;
        return NvResult::Success;
    }
    if (index >= NvCore::Container::ZbcState::TableSize) {
        return NvResult::BadParameter;
    }

    if (type == 1) {
        const auto& entry = zbc.color_table[index];
        std::copy_n(entry.color_ds.begin(), entry.color_ds.size(), params.color_ds);
        std::copy_n(entry.color_l2.begin(), entry.color_l2.size(), params.color_l2);
        params.format = entry.format;
        params.ref_cnt = entry.ref_cnt;
        return NvResult::Success;
    }
    if (type == 2) {
        const auto& entry = zbc.depth_table[index];
        params.depth = entry.depth;
        params.format = entry.format;
        params.ref_cnt = entry.ref_cnt;
        return NvResult::Success;
    }

    return NvResult::BadParameter;
}

NvResult nvhost_ctrl_gpu::FlushL2(IoctlFlushL2& params) {
    LOG_WARNING(Service_NVDRV, "(STUBBED) called");
    return NvResult::Success;
}

NvResult nvhost_ctrl_gpu::GetGpuTime(IoctlGetGpuTime& params) {
    LOG_DEBUG(Service_NVDRV, "called");
    params.gpu_time = static_cast<u64_le>(system.CoreTiming().GetGlobalTimeNs().count());
    return NvResult::Success;
}

Kernel::KEvent* nvhost_ctrl_gpu::QueryEvent(uint32_t event_id) {
    switch (event_id) {
    case 1:
        return error_notifier_event;
    case 2:
        return unknown_event;
    default:
        LOG_CRITICAL(Service_NVDRV, "Unknown Ctrl GPU Event {}", event_id);
        return nullptr;
    }
}

} // namespace Service::Nvidia::Devices
