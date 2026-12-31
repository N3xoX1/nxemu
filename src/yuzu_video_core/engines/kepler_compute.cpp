// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bitset>
#include <span>
#include <string_view>
#include "common/asserts.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/engines/ampere_context.h"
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

void KeplerCompute::CallMethod(uint32_t method, uint32_t method_argument, bool is_last_call) {
    if (ampere != nullptr && CallAmpereMethod(method, method_argument, is_last_call)) {
        return;
    }
    if (method >= Regs::NUM_REGS) {
        // The Ampere classes Switch 2 binds have more registers than the engine they run on
        LOG_DEBUG(HW_GPU, "Ignoring KeplerCompute method {:#x}", method);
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

void KeplerCompute::SetAmpereChannel(AmpereChannel* channel) {
    ampere = channel;
    execution_mask.set();
}

bool KeplerCompute::CallAmpereMethod(uint32_t method, uint32_t argument, bool is_last_call) {
    constexpr uint32_t LOAD_MME_INSTRUCTION_POINTER = 0x45;
    constexpr uint32_t LOAD_MME_INSTRUCTION = 0x46;
    constexpr uint32_t LOAD_MME_START_POINTER = 0x47;
    constexpr uint32_t LOAD_MME_START = 0x48;
    constexpr uint32_t SEND_PCAS_A = 0xAD;
    constexpr uint32_t SEND_PCAS_B = 0xAE;
    constexpr uint32_t SEND_SIGNALING_PCAS_B = 0xAF;
    constexpr uint32_t SEND_SIGNALING_PCAS2_B = 0xB0;
    constexpr uint32_t LAST_INLINE_QMD_WORD = 0x107;
    constexpr uint32_t SET_REPORT_SEMAPHORE_D = 0x6C3;

    if (method >= NUM_AMPERE_REGS) {
        CallAmpereMacro(method, argument, is_last_call);
        return true;
    }
    ampere_regs[method] = argument;
    switch (method) {
    case LOAD_MME_INSTRUCTION_POINTER:
        has_compute_macros = true;
        ampere->context.compute_macros.SetCodePointer(argument);
        return true;
    case LOAD_MME_INSTRUCTION:
        ampere->context.compute_macros.AddCode(argument);
        return true;
    case LOAD_MME_START_POINTER:
        has_compute_macros = true;
        macro_bind_index = argument;
        return true;
    case LOAD_MME_START:
        ampere->context.compute_macros.BindMacro(macro_bind_index++, argument);
        return true;
    case SEND_PCAS_A:
    case SEND_PCAS_B:
        return true;
    case SEND_SIGNALING_PCAS_B:
        if ((argument & 2) != 0) {
            SignalQmd(GPUVAddr{ampere_regs[SEND_PCAS_A]} << 8, argument);
        }
        return true;
    case SEND_SIGNALING_PCAS2_B:
        SignalQmd(GPUVAddr{ampere_regs[SEND_PCAS_A]} << 8, argument);
        return true;
    case LAST_INLINE_QMD_WORD:
        LaunchInlineQmd();
        return true;
    case SET_REPORT_SEMAPHORE_D:
        ReleaseReportSemaphore(argument);
        return true;
    default:
        return false;
    }
}

void KeplerCompute::CallAmpereMacro(uint32_t method, uint32_t argument, bool is_last_call) {
    if (ampere_macro == 0) {
        if ((method & 1) != 0) {
            LOG_ERROR(HW_GPU, "Compute macro starts on its argument method {:#x}", method);
            return;
        }
        ampere_macro = method;
    }
    macro_parameters.push_back(argument);
    if (!is_last_call) {
        return;
    }
    TuringMacroEngine& macros = ComputeMacros();
    const uint32_t start = macros.StartOf((ampere_macro - NUM_AMPERE_REGS) / 2);
    ampere_macro = 0;
    const TuringMacroInterpreter::Result result = macros.Execute(
        ampere->data_ram, start, macro_parameters,
        [this](uint32_t reg) { return reg < NUM_AMPERE_REGS ? ampere_regs[reg] : 0; },
        [this](uint32_t reg, uint32_t value) {
            if (reg >= NUM_AMPERE_REGS) {
                return false;
            }
            CallMethod(reg, value, true);
            return true;
        });
    if (!result.success) {
        LOG_ERROR(HW_GPU, "Compute macro {:#x} failed at {:#x} after {} of {} parameters: {}", start, result.pc,
                  result.consumed, macro_parameters.size(), result.error);
    }
    macro_parameters.clear();
}

TuringMacroEngine& KeplerCompute::ComputeMacros() {
    return has_compute_macros ? ampere->context.compute_macros : ampere->context.graphics_macros;
}

// The QMD is written to memory and, unless something else schedules it, launched
void KeplerCompute::LaunchInlineQmd() {
    constexpr uint32_t QMD_CONTROL = 0xA7;
    constexpr uint32_t QMD_ADDRESS_HIGH = 0xC6;
    constexpr uint32_t QMD_ADDRESS_LOW = 0xC7;
    constexpr uint32_t QMD_WORDS = 0xC8;
    constexpr uint32_t CONTROL_LAUNCH = 1U << 24;
    constexpr uint32_t QMD_WAITS = 1U << 12;
    constexpr uint32_t RESCHEDULE = 3;

    const GPUVAddr address = ((GPUVAddr{ampere_regs[QMD_ADDRESS_HIGH]} << 32) | ampere_regs[QMD_ADDRESS_LOW]) << 8;
    constexpr size_t QMD_SIZE = QmdScheduler::NUM_WORDS * sizeof(uint32_t);
    if (!memory_manager.IsFullyMappedRange(address, QMD_SIZE)) {
        LOG_ERROR(HW_GPU, "Inline QMD goes to unmapped memory at {:#x}", address);
        return;
    }
    rasterizer->AccelerateInlineToMemory(address, QMD_SIZE, std::span{reinterpret_cast<const uint8_t*>(&ampere_regs[QMD_WORDS]), QMD_SIZE});
    if ((ampere_regs[QMD_CONTROL] & CONTROL_LAUNCH) != 0 || (ampere_regs[QMD_WORDS + 4] & QMD_WAITS) == 0) {
        SignalQmd(address, RESCHEDULE);
    }
}

void KeplerCompute::SignalQmd(GPUVAddr address, uint32_t argument) {
    const std::string_view error = ampere->context.qmds.Signal(
        address, argument,
        [this](GPUVAddr qmd_address, QmdScheduler::Descriptor& qmd) {
            if (!memory_manager.IsFullyMappedRange(qmd_address, sizeof(qmd))) {
                return false;
            }
            memory_manager.ReadBlockUnsafe(qmd_address, qmd.data(), sizeof(qmd));
            return true;
        },
        [this](GPUVAddr release_address, uint32_t payload, uint32_t flags) { ReleaseQmdSemaphore(release_address, payload, flags); },
        [this](const QmdScheduler::Descriptor& qmd) { return DispatchQmd(qmd); });
    if (!error.empty()) {
        LOG_ERROR(HW_GPU, "QMD {:#x} command {:#x}: {}", address, argument, error);
    }
}

bool KeplerCompute::DispatchQmd(const QmdScheduler::Descriptor& qmd) {
    uploads.clear();
    LaunchParams launch{};
    launch.grid_dim_x.Assign(qmd[12]);
    launch.grid_dim_y.Assign(qmd[13] & 0xFFFF);
    launch.grid_dim_z.Assign(qmd[14] & 0xFFFF);
    launch.shared_alloc.Assign(qmd[17] & 0x3FFFF);
    launch.block_dim_x.Assign(qmd[18] >> 16);
    launch.block_dim_y.Assign(qmd[19] & 0xFFFF);
    launch.block_dim_z.Assign(qmd[19] >> 16);
    launch.const_buffer_enable_mask.Assign(qmd[20] & 0xFF);
    launch.local_pos_alloc.Assign(qmd[23] & 0xFFFFFF);
    launch.local_crs_alloc.Assign(qmd[50] & 0xFFFFFF);
    for (size_t slot = 0; slot < NumConstBuffers; ++slot) {
        const uint32_t high = qmd[33 + slot * 2];
        LaunchParams::ConstBufferConfig& buffer = launch.const_buffer_config[slot];
        buffer.address_low = qmd[32 + slot * 2];
        buffer.address_high.Assign(high & 0xFF);
        buffer.size.Assign(((high >> 19) & 0x1FFF) << 4);
    }
    if (launch.block_dim_x == 0 || launch.block_dim_y == 0 || launch.block_dim_z == 0) {
        return false;
    }
    // This QMD version holds the program's whole address, with no start offset
    regs.code_loc.address_low = qmd[48];
    regs.code_loc.address_high = qmd[49] & 0x1FFFF;
    dispatch = launch.LowerDispatch(std::nullopt, std::min(regs.tic.limit, (1U << 20) - 1) + 1);
    dispatch.program_base = regs.code_loc.Address();
    dispatch.texture_table = regs.tic.Address();
    dispatch.sampler_table = regs.tsc.Address();
    dispatch.texture_buffer_index = regs.tex_cb_index;
    dispatch.sampler_table_size = dispatch.linked_samplers
        ? dispatch.texture_table_size : std::min(regs.tsc.limit, (1U << 12) - 1) + 1;
    rasterizer->DispatchCompute(dispatch);
    return true;
}

void KeplerCompute::ReleaseQmdSemaphore(GPUVAddr address, uint32_t payload, uint32_t flags) {
    if ((flags & QmdScheduler::RELEASE_REDUCTION) != 0) {
        CombineSemaphore(address, payload, (flags >> 20) & 7, (flags & QmdScheduler::RELEASE_SIGNED) != 0);
        return;
    }
    if ((flags >> 30) == QmdScheduler::RELEASE_ONE_WORD) {
        rasterizer->Query({address, VideoCommon::QueryType::Payload, VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0});
        return;
    }
    rasterizer->Query({address, VideoCommon::QueryType::Payload,
                      VideoCommon::QueryPropertiesFlags::IsAFence | VideoCommon::QueryPropertiesFlags::HasTimeout, payload, 0});
}

void KeplerCompute::ReleaseReportSemaphore(uint32_t control) {
    constexpr uint32_t SET_REPORT_SEMAPHORE_A = 0x6C0;
    constexpr uint32_t OPERATION_RELEASE = 0;
    constexpr uint32_t OPERATION_REPORT_ONLY = 2;
    constexpr uint32_t REDUCTION_ENABLE = 1U << 3;
    constexpr uint32_t ONE_WORD = 1U << 28;

    const GPUVAddr address = (GPUVAddr{ampere_regs[SET_REPORT_SEMAPHORE_A] & 0x1FFFFFF} << 32) | ampere_regs[SET_REPORT_SEMAPHORE_A + 1];
    const uint32_t payload = ampere_regs[SET_REPORT_SEMAPHORE_A + 2];
    const uint32_t operation = control & 3;
    if (operation != OPERATION_RELEASE && operation != OPERATION_REPORT_ONLY) {
        LOG_ERROR(HW_GPU, "Unimplemented compute report semaphore operation {}", operation);
        return;
    }
    if ((control & REDUCTION_ENABLE) != 0) {
        CombineSemaphore(address, payload, (control >> 9) & 7, false);
        return;
    }
    rasterizer->Query({address, VideoCommon::QueryType::Payload,
                      (control & ONE_WORD) != 0 ? VideoCommon::QueryPropertiesFlags::IsAFence : VideoCommon::QueryPropertiesFlags::HasTimeout,
                      payload, 0});
}

void KeplerCompute::CombineSemaphore(GPUVAddr address, uint32_t payload, uint32_t operation, bool is_signed) {
    VideoCore::QueuedReleases& releases = rasterizer->GetQueuedReleases();
    const std::optional<DAddr> cpu_address = memory_manager.GpuToCpuAddress(address);
    if (cpu_address) {
        const std::optional<uint32_t> queued = releases.Latest(*cpu_address);
        releases.Add(*cpu_address, ReduceSemaphore(operation, is_signed,
                                                   queued ? *queued : memory_manager.Read<uint32_t>(address),
                                                   payload));
    }
    // Acquires read the queued value. Memory gets it once the work before it completes, which a
    // fence for this release alone would only report sooner to a CPU that polls the word.
    rasterizer->SignalFenceAtListEnd([this, &releases, cpu_address, address, payload, operation, is_signed] {
        const uint32_t value = ReduceSemaphore(operation, is_signed, memory_manager.Read<uint32_t>(address), payload);
        memory_manager.Write<uint32_t>(address, value);
        if (cpu_address) {
            releases.Complete(*cpu_address);
        }
    });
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
