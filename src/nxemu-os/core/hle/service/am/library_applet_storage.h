// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/service.h"

namespace Core::Memory {
class Memory;
}

namespace Kernel {
class KTransferMemory;
}

namespace Service::AM {

class LibraryAppletStorage {
public:
    virtual ~LibraryAppletStorage();
    virtual Result Read(int64_t offset, void* buffer, size_t size) = 0;
    virtual Result Write(int64_t offset, const void* buffer, size_t size) = 0;
    virtual int64_t GetSize() = 0;
    virtual Kernel::KTransferMemory* GetHandle() = 0;

    std::vector<uint8_t> GetData();
};

std::shared_ptr<LibraryAppletStorage> CreateStorage(std::vector<uint8_t>&& data);
std::shared_ptr<LibraryAppletStorage> CreateTransferMemoryStorage(Core::Memory::Memory& memory,
                                                                  Kernel::KTransferMemory* trmem,
                                                                  bool is_writable, int64_t size);
std::shared_ptr<LibraryAppletStorage> CreateHandleStorage(Core::Memory::Memory& memory,
                                                          Kernel::KTransferMemory* trmem, int64_t size);

} // namespace Service::AM
