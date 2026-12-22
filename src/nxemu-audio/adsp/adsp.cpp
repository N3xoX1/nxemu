// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/adsp/adsp.h"
#include "yuzu_common/logging/log.h"

namespace AudioCore::ADSP
{

ADSP::ADSP(IAudioHost & host, Sink::Sink & sink)
{
    audio_renderer = std::make_unique<AudioRenderer::AudioRenderer>(host, sink);
    opus_decoder = std::make_unique<OpusDecoder::OpusDecoder>(host);
    opus_decoder->Send(Direction::DSP, OpusDecoder::Message::Start);
    if (opus_decoder->Receive(Direction::Host) != OpusDecoder::Message::StartOK)
    {
        LOG_ERROR(Service_Audio, "OpusDecoder failed to initialize.");
        return;
    }
}

AudioRenderer::AudioRenderer & ADSP::AudioRenderer()
{
    return *audio_renderer.get();
}

OpusDecoder::OpusDecoder & ADSP::OpusDecoder()
{
    return *opus_decoder.get();
}

} // namespace AudioCore::ADSP
