// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Byte writer and bounded reader shared by the AOT cache and recipe files.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <type_traits>
#include <vector>

namespace NxCpu::Aot::Io {

class Writer {
public:
    explicit Writer(std::vector<uint8_t>& out) : m_out(out) {}

    template <typename T>
    void WritePod(const T& v) {
        const size_t pos = m_out.size();
        m_out.resize(pos + sizeof(T));
        std::memcpy(m_out.data() + pos, &v, sizeof(T));
    }

    template <typename T>
    void WriteTable(const std::vector<T>& table) {
        static_assert(std::is_trivially_copyable_v<T>);
        WriteBytes(table.data(), table.size() * sizeof(T));
    }

    void WriteBytes(const void* ptr, size_t n) {
        if (n == 0) return;
        const size_t pos = m_out.size();
        m_out.resize(pos + n);
        std::memcpy(m_out.data() + pos, ptr, n);
    }

    // LEB128, and zigzag for signed values
    void WriteVar(uint64_t v) {
        while (v >= 0x80) {
            m_out.push_back(static_cast<uint8_t>(v | 0x80));
            v >>= 7;
        }
        m_out.push_back(static_cast<uint8_t>(v));
    }

    void WriteSigned(int64_t v) {
        WriteVar((static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63));
    }

    // Difference of two unsigned values, wrapping
    void WriteDelta(uint64_t value, uint64_t prev) {
        WriteSigned(static_cast<int64_t>(value - prev));
    }

private:
    std::vector<uint8_t>& m_out;
};

class Reader {
public:
    Reader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

    size_t Remaining() const { return m_size - m_pos; }
    template <typename T>
    bool ReadPod(T& out) {
        if (Remaining() < sizeof(T)) return false;
        std::memcpy(&out, m_data + m_pos, sizeof(T));
        m_pos += sizeof(T);
        return true;
    }

    template <typename T>
    bool ReadTable(std::vector<T>& table, size_t count) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (count > Remaining() / sizeof(T)) return false;
        table.resize(count);
        return ReadBytes(table.data(), count * sizeof(T));
    }

    bool ReadBytes(void* dst, size_t n) {
        if (Remaining() < n) return false;
        if (n > 0) {
            std::memcpy(dst, m_data + m_pos, n);
            m_pos += n;
        }
        return true;
    }

    const uint8_t* ReadPayload(size_t n) {
        if (Remaining() < n) return nullptr;
        const uint8_t* ptr = m_data + m_pos;
        m_pos += n;
        return ptr;
    }

    bool ReadVar(uint64_t& out) {
        out = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            if (m_pos >= m_size) return false;
            const uint8_t b = m_data[m_pos++];
            out |= static_cast<uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) return shift < 63 || b <= 1;
        }
        return false;
    }

    template <typename T>
    bool ReadVarAs(T& out) {
        uint64_t v;
        if (!ReadVar(v) || v > static_cast<uint64_t>(std::numeric_limits<T>::max())) return false;
        out = static_cast<T>(v);
        return true;
    }

    bool ReadSigned(int64_t& out) {
        uint64_t v;
        if (!ReadVar(v)) return false;
        out = static_cast<int64_t>((v >> 1) ^ (~(v & 1) + 1));
        return true;
    }

    template <typename T>
    bool ReadSignedAs(T& out) {
        int64_t v;
        if (!ReadSigned(v) || v < std::numeric_limits<T>::min() || v > std::numeric_limits<T>::max()) return false;
        out = static_cast<T>(v);
        return true;
    }

    // value = prev + signed delta, wrapping; T bounds the result
    template <typename T>
    bool ReadDelta(T& out, uint64_t prev) {
        int64_t d;
        if (!ReadSigned(d)) return false;
        const uint64_t v = prev + static_cast<uint64_t>(d);
        if (v > static_cast<uint64_t>(std::numeric_limits<T>::max())) return false;
        out = static_cast<T>(v);
        return true;
    }

private:
    const uint8_t* m_data;
    size_t m_size;
    size_t m_pos = 0;
};

// Replaces dst_path by tmp_path in one step, so a reader never sees half a file
bool AtomicReplaceFile(const std::filesystem::path& tmp_path, const std::filesystem::path& dst_path);

}  // namespace NxCpu::Aot::Io
