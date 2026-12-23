// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "nxemu-audio/audio_types.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class AudioSink;

std::vector<AudioEngine> GetSinkIDs();

std::vector<std::string> ListSinkDevices(AudioEngine sink_id, bool capture);

std::unique_ptr<AudioSink> CreateSinkFromID(AudioEngine sink_id, std::string_view device_id);
