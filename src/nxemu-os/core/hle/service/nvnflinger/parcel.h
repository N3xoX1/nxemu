// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/asserts.h"
#include "module_common/log.h"
#include <cstdint>

namespace Service::android {

struct ParcelHeader {
    uint32_t data_size;
    uint32_t data_offset;
    uint32_t objects_size;
    uint32_t objects_offset;
};
static_assert(sizeof(ParcelHeader) == 16, "ParcelHeader has wrong size");

class InputParcel final {
public:
    explicit InputParcel(std::span<const uint8_t> in_data) : read_buffer(std::move(in_data)) {
        DeserializeHeader();
        [[maybe_unused]] const std::u16string token = ReadInterfaceToken();
    }

    template <typename T>
    void Read(T& val) {
        val = ReadUnaligned<T>();
        read_index = Common::AlignUp(read_index, 4);
    }

    template <typename T>
    T Read() {
        T val;
        Read(val);
        return val;
    }

    template <typename T>
    void ReadFlattened(T& val) {
        const int64_t flattened_size = Read<int64_t>();
        ASSERT(sizeof(T) == flattened_size);
        Read(val);
    }

    template <typename T>
    T ReadFlattened() {
        T val;
        ReadFlattened(val);
        return val;
    }

    template <typename T>
    T ReadUnaligned() {
        static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable.");

        // Past the end of the parcel, everything reads as zero.
        T val = T{};
        if (read_index > read_buffer.size() || read_buffer.size() - read_index < sizeof(T)) {
            LOG_ERROR(Service_Nvnflinger, "Read of {:#x} bytes at {:#x} in a parcel of {:#x} bytes",
                      sizeof(T), read_index, read_buffer.size());
            read_index = read_buffer.size();
            return val;
        }
        std::memcpy(&val, read_buffer.data() + read_index, sizeof(T));
        read_index += sizeof(T);
        return val;
    }

    template <typename T>
    const std::shared_ptr<T> ReadObject() {
        static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable.");

        const auto is_valid{Read<bool>()};

        if (is_valid) {
            auto result = std::make_shared<T>();
            ReadFlattened(*result);
            return result;
        }

        return {};
    }

    std::u16string ReadInterfaceToken() {
        [[maybe_unused]] const uint32_t unknown = Read<uint32_t>();
        const std::size_t length = Read<uint32_t>();
        const std::size_t available =
            read_index < read_buffer.size() ? read_buffer.size() - read_index : 0;
        const std::size_t count = (std::min)(length + 1, available / sizeof(char16_t));

        std::u16string token;
        token.reserve(count);

        for (std::size_t ch = 0; ch < count; ++ch) {
            token.push_back(ReadUnaligned<uint16_t>());
        }

        read_index = Common::AlignUp(read_index, 4);

        return token;
    }

    void DeserializeHeader() {
        const ParcelHeader header = ReadUnaligned<ParcelHeader>();
        // Without a whole header there is no data: the read index stays at the end.
        if (read_buffer.size() >= sizeof(ParcelHeader)) {
            read_index = header.data_offset;
        }
    }

private:
    std::span<const uint8_t> read_buffer;
    std::size_t read_index = 0;
};

class OutputParcel final {
public:
    OutputParcel() = default;

    template <typename T>
    void Write(const T& val) {
        this->WriteImpl(val, m_data_buffer);
    }

    template <typename T>
    void WriteFlattenedObject(const T* ptr) {
        if (!ptr) {
            this->Write<uint32_t>(0);
            return;
        }

        this->Write<uint32_t>(1);
        this->Write<int64_t>(sizeof(T));
        this->Write(*ptr);
    }

    template <typename T>
    void WriteFlattenedObject(const std::shared_ptr<T> ptr) {
        this->WriteFlattenedObject(ptr.get());
    }

    template <typename T>
    void WriteInterface(const T& val) {
        this->WriteImpl(val, m_data_buffer);
        this->WriteImpl(0U, m_object_buffer);
    }

    std::span<uint8_t> Serialize() {
        m_output_buffer.resize(sizeof(ParcelHeader) + m_data_buffer.size() +
                               m_object_buffer.size());

        ParcelHeader header{};
        header.data_size = static_cast<uint32_t>(m_data_buffer.size());
        header.data_offset = sizeof(ParcelHeader);
        header.objects_size = static_cast<uint32_t>(m_object_buffer.size());
        header.objects_offset = header.data_offset + header.data_size;

        std::memcpy(m_output_buffer.data(), &header, sizeof(ParcelHeader));
        std::ranges::copy(m_data_buffer, m_output_buffer.data() + header.data_offset);
        std::ranges::copy(m_object_buffer, m_output_buffer.data() + header.objects_offset);

        return m_output_buffer;
    }

private:
    template <typename T, size_t BufferSize>
        requires(std::is_trivially_copyable_v<T>)
    void WriteImpl(const T& val, boost::container::small_vector<uint8_t, BufferSize>& buffer) {
        const size_t aligned_size = Common::AlignUp(sizeof(T), 4);
        const size_t old_size = buffer.size();
        buffer.resize(old_size + aligned_size);

        std::memcpy(buffer.data() + old_size, &val, sizeof(T));
    }

private:
    boost::container::small_vector<uint8_t, 0x1B0> m_data_buffer;
    boost::container::small_vector<uint8_t, 0x40> m_object_buffer;
    boost::container::small_vector<uint8_t, 0x200> m_output_buffer;
};

} // namespace Service::android
