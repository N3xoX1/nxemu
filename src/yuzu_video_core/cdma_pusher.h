// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "common/polyfill_thread.h"

#include <memory>
#include <vector>

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>

namespace Common {
class StateArchive;
}

namespace Tegra {

namespace Host1x {
class Control;
class Host1x;
class Nvdec;
class SyncptIncrManager;
class Vic;
} // namespace Host1x

enum class ChSubmissionMode : uint32_t {
    SetClass = 0,
    Incrementing = 1,
    NonIncrementing = 2,
    Mask = 3,
    Immediate = 4,
    Restart = 5,
    Gather = 6,
};

enum class ChClassId : uint32_t {
    NoClass = 0x0,
    Control = 0x1,
    VideoEncodeMpeg = 0x20,
    VideoEncodeNvEnc = 0x21,
    VideoStreamingVi = 0x30,
    VideoStreamingIsp = 0x32,
    VideoStreamingIspB = 0x34,
    VideoStreamingViI2c = 0x36,
    GraphicsVic = 0x5d,
    Graphics3D = 0x60,
    GraphicsGpu = 0x61,
    Tsec = 0xe0,
    TsecB = 0xe1,
    NvJpg = 0xc0,
    NvDec = 0xf0
};

union ChCommandHeader {
    uint32_t raw;
    BitField<0, 16, uint32_t> value;
    BitField<16, 12, uint32_t> method_offset;
    BitField<28, 4, ChSubmissionMode> submission_mode;
};
static_assert(sizeof(ChCommandHeader) == sizeof(uint32_t), "ChCommand header is an invalid size");

struct ChCommand {
    ChClassId class_id{};
    int method_offset{};
    std::vector<uint32_t> arguments;
};

using ChCommandHeaderList = std::vector<ChCommandHeader>;

struct ThiRegisters {
    u32_le increment_syncpt{};
    INSERT_PADDING_WORDS(1);
    u32_le increment_syncpt_error{};
    u32_le ctx_switch_incremement_syncpt{};
    INSERT_PADDING_WORDS(4);
    u32_le ctx_switch{};
    INSERT_PADDING_WORDS(1);
    u32_le ctx_syncpt_eof{};
    INSERT_PADDING_WORDS(5);
    u32_le method_0{};
    u32_le method_1{};
    INSERT_PADDING_WORDS(12);
    u32_le int_status{};
    u32_le int_mask{};
};

enum class ThiMethod : uint32_t {
    IncSyncpt = offsetof(ThiRegisters, increment_syncpt) / sizeof(uint32_t),
    SetMethod0 = offsetof(ThiRegisters, method_0) / sizeof(uint32_t),
    SetMethod1 = offsetof(ThiRegisters, method_1) / sizeof(uint32_t),
};

class CDmaPusher {
public:
    explicit CDmaPusher(Host1x::Host1x& host1x, std::stop_token stop = {});
    ~CDmaPusher();

    /// Process the command entry
    void ProcessEntries(ChCommandHeaderList&& entries);

    void Serialize(Common::StateArchive & ar);

private:
    /// Invoke command class devices to execute the command based on the current state
    void ExecuteCommand(uint32_t state_offset, uint32_t data);

    /// Write arguments value to the ThiRegisters member at the specified offset
    void ThiStateWrite(ThiRegisters& state, uint32_t offset, uint32_t argument);

    std::stop_token stop;
    Host1x::Host1x& host1x;
    std::shared_ptr<Tegra::Host1x::Nvdec> nvdec_processor;
    std::unique_ptr<Tegra::Host1x::Vic> vic_processor;
    std::unique_ptr<Tegra::Host1x::Control> host1x_processor;
    std::unique_ptr<Host1x::SyncptIncrManager> sync_manager;
    ChClassId current_class{};
    ThiRegisters vic_thi_state{};
    ThiRegisters nvdec_thi_state{};

    uint32_t count{};
    uint32_t offset{};
    uint32_t mask{};
    bool incrementing{};
};

} // namespace Tegra
