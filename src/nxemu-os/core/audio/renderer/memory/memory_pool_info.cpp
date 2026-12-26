// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/renderer/memory/memory_pool_info.h"

namespace AudioCore::Renderer {

uint64_t MemoryPoolInfo::GetCpuAddress() const {
    return cpu_address;
}

uint64_t MemoryPoolInfo::GetDspAddress() const {
    return dsp_address;
}

uint64_t MemoryPoolInfo::GetSize() const {
    return size;
}

MemoryPoolInfo::Location MemoryPoolInfo::GetLocation() const {
    return location;
}

void MemoryPoolInfo::SetCpuAddress(const uint64_t address, const uint64_t size_) {
    cpu_address = address;
    size = size_;
}

void MemoryPoolInfo::SetDspAddress(const uint64_t address) {
    dsp_address = address;
}

bool MemoryPoolInfo::Contains(const uint64_t address_, const uint64_t size_) const {
    return cpu_address <= address_ && (address_ + size_) <= (cpu_address + size);
}

bool MemoryPoolInfo::IsMapped() const {
    return dsp_address != 0;
}

uint64_t MemoryPoolInfo::Translate(const uint64_t address, const uint64_t size_) const {
    if (!Contains(address, size_)) {
        return 0;
    }

    if (!IsMapped()) {
        return 0;
    }

    return dsp_address + (address - cpu_address);
}

void MemoryPoolInfo::SetUsed(const bool used) {
    in_use = used;
}

bool MemoryPoolInfo::IsUsed() const {
    return in_use;
}

} // namespace AudioCore::Renderer
