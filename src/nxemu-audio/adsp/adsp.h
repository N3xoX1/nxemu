// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "nxemu-audio/adsp/apps/audio_renderer/audio_renderer.h"
#include "nxemu-audio/adsp/apps/opus/opus_decoder.h"
#include "yuzu_common/common_types.h"

class AudioSink;

// Only the AudioRenderer and OpusDecoder apps are emulated. Gmix, the final mixer, is skipped:
// the host OS does the mixing.
class ADSP
{
public:
    explicit ADSP(IAudioHost & host, AudioSink & sink);
    ~ADSP() = default;

    AdspAudioRenderer & AudioRenderer();
    AdspOpusDecoder & OpusDecoder();

private:
    std::unique_ptr<AdspAudioRenderer> audio_renderer{};
    std::unique_ptr<AdspOpusDecoder> opus_decoder{};
};
