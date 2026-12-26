// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <stdexcept>
#include <cstdint>
#include "yuzu_video_core/host1x/codecs/stream.h"

namespace Common {

Stream::Stream() = default;
Stream::~Stream() = default;

void Stream::Seek(int32_t offset, SeekOrigin origin) {
    if (origin == SeekOrigin::SetOrigin) {
        if (offset < 0) {
            position = 0;
        } else if (position >= buffer.size()) {
            position = buffer.size();
        } else {
            position = offset;
        }
    } else if (origin == SeekOrigin::FromCurrentPos) {
        Seek(static_cast<int32_t>(position) + offset, SeekOrigin::SetOrigin);
    } else if (origin == SeekOrigin::FromEnd) {
        Seek(static_cast<int32_t>(buffer.size()) - offset, SeekOrigin::SetOrigin);
    }
}

uint8_t Stream::ReadByte() {
    if (position < buffer.size()) {
        return buffer[position++];
    } else {
        throw std::out_of_range("Attempting to read a byte not within the buffer range");
    }
}

void Stream::WriteByte(uint8_t byte) {
    if (position == buffer.size()) {
        buffer.push_back(byte);
        position++;
    } else {
        buffer.insert(buffer.begin() + position, byte);
    }
}

} // namespace Common
