// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string_view>

#include "core/file_sys/vfs/vfs.h"

namespace FileSys {

class StaticVfsFile : public VfsFile {
public:
    explicit StaticVfsFile(uint8_t value_, std::size_t size_ = 0, std::string name_ = "",
                           VirtualDir parent_ = nullptr)
        : value{value_}, size{size_}, name{std::move(name_)}, parent{std::move(parent_)} {}

    std::string GetName() const override {
        return name;
    }

    std::size_t GetSize() const override {
        return size;
    }

    bool Resize(std::size_t new_size) override {
        size = new_size;
        return true;
    }

    VirtualDir GetContainingDirectory() const override {
        return parent;
    }

    bool IsWritable() const override {
        return false;
    }

    bool IsReadable() const override {
        return true;
    }

    std::size_t Read(uint8_t* data, std::size_t length, std::size_t offset) const override {
        // Past the end, size - offset would wrap and the whole length would count as read.
        if (offset >= size) {
            return 0;
        }
        const std::size_t read = std::min(length, size - offset);
        std::fill(data, data + read, value);
        return read;
    }

    std::size_t Write(const uint8_t* data, std::size_t length, std::size_t offset) override {
        return 0;
    }

    std::optional<uint8_t> ReadByte(std::size_t offset) const override {
        if (offset >= size) {
            return std::nullopt;
        }

        return value;
    }

    std::vector<uint8_t> ReadBytes(std::size_t length, std::size_t offset) const override {
        if (offset >= size) {
            return {};
        }
        const std::size_t read = std::min(length, size - offset);
        return std::vector<uint8_t>(read, value);
    }

    bool Rename(std::string_view new_name) override {
        name = new_name;
        return true;
    }

private:
    uint8_t value;
    std::size_t size;
    std::string name;
    VirtualDir parent;
};

} // namespace FileSys
