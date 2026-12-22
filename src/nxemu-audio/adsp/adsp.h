// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "nxemu-audio/adsp/apps/audio_renderer/audio_renderer.h"
#include "nxemu-audio/adsp/apps/opus/opus_decoder.h"
#include "yuzu_common/common_types.h"

namespace AudioCore
{
namespace Sink
{
class Sink;
}

namespace ADSP
{

// Only the AudioRenderer and OpusDecoder apps are emulated. Gmix, the final mixer, is skipped:
// the host OS does the mixing.
class ADSP
{
public:
    explicit ADSP(IAudioHost & host, Sink::Sink & sink);
    ~ADSP() = default;

    AudioRenderer::AudioRenderer & AudioRenderer();
    OpusDecoder::OpusDecoder & OpusDecoder();

private:
    std::unique_ptr<AudioRenderer::AudioRenderer> audio_renderer{};
    std::unique_ptr<OpusDecoder::OpusDecoder> opus_decoder{};
};

} // namespace ADSP
} // namespace AudioCore
