// SPDX-FileCopyrightText: Ryujinx Team and Contributors
// SPDX-License-Identifier: MIT

#include <bit>
#include "common/state_archive.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "yuzu_video_core/cdma_pusher.h"
#include "yuzu_video_core/host1x/control.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/host1x/nvdec.h"
#include "yuzu_video_core/host1x/nvdec_common.h"
#include "yuzu_video_core/host1x/sync_manager.h"
#include "yuzu_video_core/host1x/vic.h"
#include "yuzu_video_core/memory_manager.h"

template <>
inline constexpr bool Common::IsStatePlain<Tegra::ThiRegisters> = true;

namespace Tegra {
CDmaPusher::CDmaPusher(Host1x::Host1x& host1x_, std::stop_token stop_) : stop{stop_},
    host1x{host1x_}, 
    nvdec_processor(std::make_shared<Host1x::Nvdec>(host1x)),
    vic_processor(std::make_unique<Host1x::Vic>(host1x, nvdec_processor)),
    host1x_processor(std::make_unique<Host1x::Control>(host1x, stop)),
    sync_manager(std::make_unique<Host1x::SyncptIncrManager>(host1x))
{
}

CDmaPusher::~CDmaPusher() = default;

void CDmaPusher::ProcessEntries(ChCommandHeaderList&& entries)
{
    for (const ChCommandHeader& value : entries) 
    {
        if (stop.stop_requested()) return;
        if (mask != 0)
        {
            const uint32_t lbs = static_cast<uint32_t>(std::countr_zero(mask));
            mask &= ~(1U << lbs);
            ExecuteCommand(offset + lbs, value.raw);
            continue;
        } else if (count != 0) {
            --count;
            ExecuteCommand(offset, value.raw);
            if (incrementing) {
                ++offset;
            }
            continue;
        }
        const ChSubmissionMode mode = value.submission_mode.Value();
        switch (mode) {
        case ChSubmissionMode::SetClass: {
            mask = value.value & 0x3f;
            offset = value.method_offset;
            current_class = static_cast<ChClassId>((value.value >> 6) & 0x3ff);
            break;
        }
        case ChSubmissionMode::Incrementing:
        case ChSubmissionMode::NonIncrementing:
            count = value.value;
            offset = value.method_offset;
            incrementing = mode == ChSubmissionMode::Incrementing;
            break;
        case ChSubmissionMode::Mask:
            mask = value.value;
            offset = value.method_offset;
            break;
        case ChSubmissionMode::Immediate: {
            const uint32_t data = value.value & 0xfff;
            offset = value.method_offset;
            ExecuteCommand(offset, data);
            break;
        }
        default:
            UNIMPLEMENTED_MSG("ChSubmission mode {} is not implemented!", static_cast<uint32_t>(mode));
            break;
        }
    }
}

void CDmaPusher::Serialize(Common::StateArchive & ar)
{
    ar(*nvdec_processor, *vic_processor, *host1x_processor);
    ar(current_class, vic_thi_state, nvdec_thi_state, count, offset, mask, incrementing);
}

void CDmaPusher::ExecuteCommand(uint32_t state_offset, uint32_t data)
{
    // The guest chooses the 12-bit offset, and masks and incrementing writes go past it
    const bool is_thi_class = current_class == ChClassId::NvDec || current_class == ChClassId::GraphicsVic;
    if (is_thi_class && state_offset >= sizeof(ThiRegisters) / sizeof(uint32_t))
    {
        LOG_ERROR(HW_GPU, "Class {:#x} has no method {:#x}, dropping {:#x}", static_cast<uint32_t>(current_class), state_offset, data);
        return;
    }
    switch (current_class)
    {
    case ChClassId::NvDec:
        ThiStateWrite(nvdec_thi_state, state_offset, data);
        switch (static_cast<ThiMethod>(state_offset))
        {
        case ThiMethod::IncSyncpt: {
            LOG_DEBUG(Service_NVDRV, "NVDEC Class IncSyncpt Method");
            const uint32_t syncpoint_id = static_cast<uint32_t>(data & 0xFF);
            const uint32_t cond = static_cast<uint32_t>((data >> 8) & 0xFF);
            if (cond == 0)
            {
                sync_manager->Increment(syncpoint_id);
            }
            else
            {
                sync_manager->SignalDone(sync_manager->IncrementWhenDone(static_cast<uint32_t>(current_class), syncpoint_id));
            }
            break;
        }
        case ThiMethod::SetMethod1:
            LOG_DEBUG(Service_NVDRV, "NVDEC method 0x{:X}", static_cast<uint32_t>(nvdec_thi_state.method_0));
            {
                std::scoped_lock memory_lock{host1x.MemoryMutex()};
                nvdec_processor->ProcessMethod(nvdec_thi_state.method_0, data);
            }
            break;
        default:
            break;
        }
        break;
    case ChClassId::GraphicsVic:
        ThiStateWrite(vic_thi_state, static_cast<uint32_t>(state_offset), data);
        switch (static_cast<ThiMethod>(state_offset)) {
        case ThiMethod::IncSyncpt: {
            LOG_DEBUG(Service_NVDRV, "VIC Class IncSyncpt Method");
            const uint32_t syncpoint_id = static_cast<uint32_t>(data & 0xFF);
            const uint32_t cond = static_cast<uint32_t>((data >> 8) & 0xFF);
            if (cond == 0)
            {
                sync_manager->Increment(syncpoint_id);
            }
            else
            {
                sync_manager->SignalDone(sync_manager->IncrementWhenDone(static_cast<uint32_t>(current_class), syncpoint_id));
            }
            break;
        }
        case ThiMethod::SetMethod1:
            LOG_DEBUG(Service_NVDRV, "VIC method 0x{:X}, Args=({})", static_cast<uint32_t>(vic_thi_state.method_0), data);
            {
                std::scoped_lock memory_lock{host1x.MemoryMutex()};
                vic_processor->ProcessMethod(static_cast<Host1x::Vic::Method>(vic_thi_state.method_0), data);
            }
            break;
        default:
            break;
        }
        break;
    case ChClassId::Control:
        // This device is mainly for syncpoint synchronization
        LOG_DEBUG(Service_NVDRV, "Host1X Class Method");
        host1x_processor->ProcessMethod(static_cast<Host1x::Control::Method>(state_offset), data);
        break;
    default:
        UNIMPLEMENTED_MSG("Current class not implemented {:X}", static_cast<uint32_t>(current_class));
        break;
    }
}

void CDmaPusher::ThiStateWrite(ThiRegisters& state, uint32_t state_offset, uint32_t argument) 
{
    uint8_t * const offset_ptr = reinterpret_cast<uint8_t *>(&state) + sizeof(uint32_t) * state_offset;
    std::memcpy(offset_ptr, &argument, sizeof(uint32_t));
}

} // namespace Tegra
