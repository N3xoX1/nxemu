// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/state_archive.h"
#include "module_common/assert_format.h"
#include "yuzu_video_core/host1x/host1x.h"
#include "yuzu_video_core/host1x/nvdec.h"

namespace Tegra::Host1x {

#define NVDEC_REG_INDEX(field_name)                                                                \
    (offsetof(NvdecCommon::NvdecRegisters, field_name) / sizeof(uint64_t))

Nvdec::Nvdec(Host1x& host1x_)
    : host1x(host1x_), state{}, codec(std::make_unique<Codec>(host1x, state)) {}

Nvdec::~Nvdec() = default;

void Nvdec::ProcessMethod(uint32_t method, uint32_t argument) {
    state.reg_array[method] = static_cast<uint64_t>(argument) << 8;

    switch (method) {
    case NVDEC_REG_INDEX(set_codec_id):
        codec->SetTargetCodec(static_cast<NvdecCommon::VideoCodec>(argument));
        break;
    case NVDEC_REG_INDEX(execute):
        Execute();
        break;
    }
}

std::unique_ptr<FFmpeg::Frame> Nvdec::GetFrame() {
    return codec->GetCurrentFrame();
}

void Nvdec::Serialize(Common::StateArchive& ar) {
    // The images that the codec keeps are not saved. It starts again with the next full image.
    NvdecCommon::VideoCodec codec_id = codec->GetCurrentCodec();
    ar(state.reg_array, codec_id);
    if (ar.IsLoading()) {
        codec->SetTargetCodec(codec_id);
    }
}

void Nvdec::Execute()
{
    switch (codec->GetCurrentCodec())
    {
    case NvdecCommon::VideoCodec::H264:
    case NvdecCommon::VideoCodec::VP8:
    case NvdecCommon::VideoCodec::VP9:
        codec->Decode();
        break;
    default:
        UNIMPLEMENTED_MSG("Codec {}", codec->GetCurrentCodecName());
        break;
    }
}

} // namespace Tegra::Host1x
