// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <unordered_map>
#include <vector>

#include "common/scratch_buffer.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/service.h"

namespace Service::Nvidia::NvCore {
class SyncpointWait;
}

namespace Service::Nvidia {

class NVDRV final : public ServiceFramework<NVDRV> {
public:
    explicit NVDRV(Core::System& system_, std::shared_ptr<Module> nvdrv_, const char* name);
    ~NVDRV() override;

    std::shared_ptr<Module> GetModule() const {
        return nvdrv;
    }

    void Serialize(SaveState::Archive& ar);
    void ForgetRequest(const HLERequestContext& ctx) override;

private:
    void Open(HLERequestContext& ctx);
    void Ioctl1(HLERequestContext& ctx);
    void Ioctl2(HLERequestContext& ctx);
    void Ioctl3(HLERequestContext& ctx);
    void Close(HLERequestContext& ctx);
    void Initialize(HLERequestContext& ctx);
    void QueryEvent(HLERequestContext& ctx);
    void SetAruid(HLERequestContext& ctx);
    void SetGraphicsFirmwareMemoryMarginEnabled(HLERequestContext& ctx);
    void GetStatus(HLERequestContext& ctx);
    void DumpGraphicsMemoryInfo(HLERequestContext& ctx);

    void ServiceError(HLERequestContext& ctx, NvResult result);
    void PrepareOutputBuffer(HLERequestContext& ctx, Common::ScratchBuffer<uint8_t>& buffer, size_t index);

    std::shared_ptr<Module> nvdrv;

    struct DeferredIoctl {
        std::vector<uint8_t> input;
        std::unique_ptr<NvCore::SyncpointWait> wait;
    };
    std::unordered_map<const HLERequestContext*, DeferredIoctl> deferred_ioctls;

    uint64_t pid{};
    bool is_initialized{};
    NvCore::SessionId session_id{};
    Common::ScratchBuffer<uint8_t> output_buffer;
    Common::ScratchBuffer<uint8_t> inline_output_buffer;
    std::shared_ptr<IpcResponseBufferPool> output_pool;
};

} // namespace Service::Nvidia
