// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "nxemu-audio/adsp/adsp.h"
#include "yuzu_common/logging/log.h"

ADSP::ADSP(IAudioHost & host, AudioSink & sink)
{
    audio_renderer = std::make_unique<AdspAudioRenderer>(host, sink);
    opus_decoder = std::make_unique<AdspOpusDecoder>(host);
    opus_decoder->Send(MailboxDirection::DSP, AdspOpusDecoder::Message::Start);
    if (opus_decoder->Receive(MailboxDirection::Host) != AdspOpusDecoder::Message::StartOK)
    {
        LOG_ERROR(Service_Audio, "OpusDecoder failed to initialize.");
        return;
    }
}

AdspAudioRenderer & ADSP::AudioRenderer()
{
    return *audio_renderer.get();
}

AdspOpusDecoder & ADSP::OpusDecoder()
{
    return *opus_decoder.get();
}
