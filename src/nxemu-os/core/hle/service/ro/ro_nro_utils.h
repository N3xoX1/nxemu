// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <random>

#include <cstdint>

namespace Kernel {
class KProcess;
}

union Result;

namespace Service::RO {

Result MapNro(uint64_t* out_base_address, Kernel::KProcess* process, uint64_t nro_heap_address,
              uint64_t nro_heap_size, uint64_t bss_heap_address, uint64_t bss_heap_size,
              std::mt19937_64& generate_random);
Result SetNroPerms(Kernel::KProcess* process, uint64_t base_address, uint64_t rx_size, uint64_t ro_size,
                   uint64_t rw_size);
Result UnmapNro(Kernel::KProcess* process, uint64_t base_address, uint64_t nro_heap_address,
                uint64_t nro_heap_size, uint64_t bss_heap_address, uint64_t bss_heap_size);

} // namespace Service::RO
