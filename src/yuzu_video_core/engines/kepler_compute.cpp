// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bitset>
#include "common/asserts.h"
#include "module_common/log.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/kepler_compute.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/memory_manager.h"
#include "yuzu_video_core/rasterizer_interface.h"
#include "yuzu_video_core/textures/decoders.h"

namespace Tegra::Engines {

KeplerCompute::KeplerCompute(MemoryManager& memory_manager_)
    : memory_manager{memory_manager_}, upload_state{memory_manager, regs.upload} {
    execution_mask.reset();
    execution_mask[KEPLER_COMPUTE_REG_INDEX(exec_upload)] = true;
    execution_mask[KEPLER_COMPUTE_REG_INDEX(data_upload)] = true;
    execution_mask[KEPLER_COMPUTE_REG_INDEX(launch)] = true;
}

KeplerCompute::~KeplerCompute() = default;

void KeplerCompute::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
    upload_state.BindRasterizer(rasterizer);
}

void KeplerCompute::ConsumeSinkImpl() {
    for (auto [method, value] : method_sink) {
        if (method < Regs::NUM_REGS) {
            regs.reg_array[method] = value;
        }
    }
    method_sink.clear();
}

void KeplerCompute::CallMethod(uint32_t method, uint32_t method_argument, bool) {
    if (method >= Regs::NUM_REGS) {
        LOG_ERROR(HW_GPU, "Invalid KeplerCompute register 0x{:x}", method);
        return;
    }

    regs.reg_array[method] = method_argument;

    switch (method) {
    case KEPLER_COMPUTE_REG_INDEX(exec_upload): {
        UploadInfo info{.upload_address = upload_address,
                        .exec_address = upload_state.ExecTargetAddress(),
                        .copy_size = upload_state.GetUploadSize(),
                        .was_dirty = upload_dirty};
        // Only a launch reads and clears this list. A game that uploads through this engine
        // without launching would grow it for the whole session (Lichii #1908: 768 MiB after
        // ~90 minutes). A launch only uses the uploads since the previous one: keep the newest.
        constexpr size_t MaxPendingUploads = 4096;
        if (uploads.size() >= MaxPendingUploads) {
            uploads.erase(uploads.begin(), uploads.begin() + MaxPendingUploads / 2);
        }
        uploads.push_back(info);
        upload_state.ProcessExec(regs.exec_upload.linear != 0);
        break;
    }
    case KEPLER_COMPUTE_REG_INDEX(data_upload): {
        upload_address = current_dma_segment;
        upload_dirty = current_dirty;
        current_dirty = false;
        upload_state.ProcessData(method_argument);
        break;
    }
    case KEPLER_COMPUTE_REG_INDEX(launch): {
        // SEND_SIGNALING_PCAS_B: bit 0 invalidates the launch description, bit 1 schedules it.
        // World of Goo 2 writes 1 for every entry of its ring, some of them never filled. The
        // uploads stay: a launch scheduled later can still take its size from one of them.
        constexpr uint32_t ScheduleBit = 2;
        if ((method_argument & ScheduleBit) == 0) {
            break;
        }
        const GPUVAddr launch_desc_loc = regs.launch_desc_loc.Address();

        std::optional<GPUVAddr> indirect;
        for (const UploadInfo& data : uploads) {
            const GPUVAddr offset = data.exec_address - launch_desc_loc;
            if (offset / sizeof(uint32_t) == LAUNCH_REG_INDEX(grid_dim_x)) {
                const bool source_dirty =
                    memory_manager.IsMemoryDirty(data.upload_address, data.copy_size);
                if (data.was_dirty || source_dirty) {
                    indirect = data.upload_address;
                }
            }
        }
        uploads.clear();
        ProcessLaunch(indirect);
        break;
    }
    default:
        break;
    }
}

void KeplerCompute::CallMultiMethod(uint32_t method, const uint32_t* base_start, uint32_t amount,
                                    uint32_t methods_pending) {
    switch (method) {
    case KEPLER_COMPUTE_REG_INDEX(data_upload):
        upload_address = current_dma_segment;
        upload_dirty = current_dirty;
        current_dirty = false;
        upload_state.ProcessData(base_start, amount);
        return;
    default:
        for (uint32_t i = 0; i < amount; i++) {
            CallMethod(method, base_start[i], methods_pending - i <= 1);
        }
        break;
    }
}

void KeplerCompute::ProcessLaunch(std::optional<GPUVAddr> indirect) {
    const GPUVAddr launch_desc_loc = regs.launch_desc_loc.Address();
    LaunchParams launch{};
    memory_manager.ReadBlockUnsafe(launch_desc_loc, &launch, sizeof(launch));
    dispatch = launch.LowerDispatch(indirect, std::min(regs.tic.limit, (1U << 20) - 1) + 1);
    dispatch.program_base = regs.code_loc.Address();
    dispatch.texture_table = regs.tic.Address();
    dispatch.sampler_table = regs.tsc.Address();
    dispatch.texture_buffer_index = regs.tex_cb_index;
    dispatch.sampler_table_size = dispatch.linked_samplers
        ? dispatch.texture_table_size : std::min(regs.tsc.limit, (1U << 12) - 1) + 1;
    rasterizer->DispatchCompute(dispatch);
}

Texture::TICEntry KeplerCompute::GetTICEntry(uint32_t tic_index) const {
    const GPUVAddr tic_address_gpu{regs.tic.Address() + tic_index * sizeof(Texture::TICEntry)};

    Texture::TICEntry tic_entry;
    memory_manager.ReadBlockUnsafe(tic_address_gpu, &tic_entry, sizeof(Texture::TICEntry));
    return tic_entry;
}

Texture::TSCEntry KeplerCompute::GetTSCEntry(uint32_t tsc_index) const {
    const GPUVAddr tsc_address_gpu{regs.tsc.Address() + tsc_index * sizeof(Texture::TSCEntry)};

    Texture::TSCEntry tsc_entry;
    memory_manager.ReadBlockUnsafe(tsc_address_gpu, &tsc_entry, sizeof(Texture::TSCEntry));
    return tsc_entry;
}

} // namespace Tegra::Engines
