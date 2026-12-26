// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/alignment.h"
#include "common/bit_field.h"
#include <array>
#include <cstdint>
#include "core/hle/kernel/k_thread.h"

namespace Kernel {

constexpr inline size_t MessageBufferSize = 0x100;

class MessageBuffer {
public:
    class MessageHeader {
    private:
        static constexpr inline uint64_t NullTag = 0;

    public:
        enum ReceiveListCountType : uint32_t {
            ReceiveListCountType_None = 0,
            ReceiveListCountType_ToMessageBuffer = 1,
            ReceiveListCountType_ToSingleBuffer = 2,

            ReceiveListCountType_CountOffset = 2,
            ReceiveListCountType_CountMax = 13,
        };

    private:
        union {
            std::array<uint32_t, 2> raw;

            struct {
                // Define fields for the first header word.
                union {
                    BitField<0, 16, uint16_t> tag;
                    BitField<16, 4, uint32_t> pointer_count;
                    BitField<20, 4, uint32_t> send_count;
                    BitField<24, 4, uint32_t> receive_count;
                    BitField<28, 4, uint32_t> exchange_count;
                };

                // Define fields for the second header word.
                union {
                    BitField<0, 10, uint32_t> raw_count;
                    BitField<10, 4, ReceiveListCountType> receive_list_count;
                    BitField<14, 6, uint32_t> reserved0;
                    BitField<20, 11, uint32_t> receive_list_offset;
                    BitField<31, 1, uint32_t> has_special_header;
                };
            };
        } m_header;

    public:
        constexpr MessageHeader() : m_header{} {}

        constexpr MessageHeader(uint16_t tag, bool special, int32_t ptr, int32_t send, int32_t recv, int32_t exch,
                                int32_t raw, ReceiveListCountType recv_list)
            : m_header{} {
            m_header.raw[0] = 0;
            m_header.raw[1] = 0;

            m_header.tag.Assign(tag);
            m_header.pointer_count.Assign(ptr);
            m_header.send_count.Assign(send);
            m_header.receive_count.Assign(recv);
            m_header.exchange_count.Assign(exch);

            m_header.raw_count.Assign(raw);
            m_header.receive_list_count.Assign(recv_list);
            m_header.has_special_header.Assign(special);
        }

        explicit MessageHeader(const MessageBuffer& buf) : m_header{} {
            buf.Get(0, m_header.raw.data(), 2);
        }

        explicit MessageHeader(const uint32_t* msg) : m_header{{msg[0], msg[1]}} {}

        constexpr uint16_t GetTag() const {
            return m_header.tag;
        }

        constexpr int32_t GetPointerCount() const {
            return m_header.pointer_count;
        }

        constexpr int32_t GetSendCount() const {
            return m_header.send_count;
        }

        constexpr int32_t GetReceiveCount() const {
            return m_header.receive_count;
        }

        constexpr int32_t GetExchangeCount() const {
            return m_header.exchange_count;
        }

        constexpr int32_t GetMapAliasCount() const {
            return this->GetSendCount() + this->GetReceiveCount() + this->GetExchangeCount();
        }

        constexpr int32_t GetRawCount() const {
            return m_header.raw_count;
        }

        constexpr ReceiveListCountType GetReceiveListCount() const {
            return m_header.receive_list_count;
        }

        constexpr int32_t GetReceiveListOffset() const {
            return m_header.receive_list_offset;
        }

        constexpr bool GetHasSpecialHeader() const {
            return m_header.has_special_header.Value() != 0;
        }

        constexpr void SetReceiveListCount(ReceiveListCountType recv_list) {
            m_header.receive_list_count.Assign(recv_list);
        }

        constexpr const uint32_t* GetData() const {
            return m_header.raw.data();
        }

        static constexpr size_t GetDataSize() {
            return sizeof(m_header);
        }
    };

    class SpecialHeader {
    private:
        union {
            std::array<uint32_t, 1> raw;

            // Define fields for the header word.
            BitField<0, 1, uint32_t> has_process_id;
            BitField<1, 4, uint32_t> copy_handle_count;
            BitField<5, 4, uint32_t> move_handle_count;
        } m_header;
        bool m_has_header;

    public:
        constexpr explicit SpecialHeader(bool pid, int32_t copy, int32_t move)
            : m_header{}, m_has_header(true) {
            m_header.has_process_id.Assign(pid);
            m_header.copy_handle_count.Assign(copy);
            m_header.move_handle_count.Assign(move);
        }

        constexpr explicit SpecialHeader(bool pid, int32_t copy, int32_t move, bool _has_header)
            : m_header{}, m_has_header(_has_header) {
            m_header.has_process_id.Assign(pid);
            m_header.copy_handle_count.Assign(copy);
            m_header.move_handle_count.Assign(move);
        }

        explicit SpecialHeader(const MessageBuffer& buf, const MessageHeader& hdr)
            : m_header{}, m_has_header(hdr.GetHasSpecialHeader()) {
            if (m_has_header) {
                buf.Get(static_cast<int32_t>(MessageHeader::GetDataSize() / sizeof(uint32_t)),
                        m_header.raw.data(), sizeof(m_header) / sizeof(uint32_t));
            }
        }

        constexpr bool GetHasProcessId() const {
            return m_header.has_process_id.Value() != 0;
        }

        constexpr int32_t GetCopyHandleCount() const {
            return m_header.copy_handle_count;
        }

        constexpr int32_t GetMoveHandleCount() const {
            return m_header.move_handle_count;
        }

        constexpr const uint32_t* GetHeader() const {
            return m_header.raw.data();
        }

        constexpr size_t GetHeaderSize() const {
            if (m_has_header) {
                return sizeof(m_header);
            } else {
                return 0;
            }
        }

        constexpr size_t GetDataSize() const {
            if (m_has_header) {
                return (this->GetHasProcessId() ? sizeof(uint64_t) : 0) +
                       (this->GetCopyHandleCount() * sizeof(Handle)) +
                       (this->GetMoveHandleCount() * sizeof(Handle));
            } else {
                return 0;
            }
        }
    };

    class MapAliasDescriptor {
    public:
        enum class Attribute : uint32_t {
            Ipc = 0,
            NonSecureIpc = 1,
            NonDeviceIpc = 3,
        };

    private:
        static constexpr uint32_t SizeLowCount = 32;
        static constexpr uint32_t SizeHighCount = 4;
        static constexpr uint32_t AddressLowCount = 32;
        static constexpr uint32_t AddressMidCount = 4;

        constexpr uint32_t GetAddressMid(uint64_t address) {
            return static_cast<uint32_t>(address >> AddressLowCount) & ((1U << AddressMidCount) - 1);
        }

        constexpr uint32_t GetAddressHigh(uint64_t address) {
            return static_cast<uint32_t>(address >> (AddressLowCount + AddressMidCount));
        }

    private:
        union {
            std::array<uint32_t, 3> raw;

            struct {
                // Define fields for the first two words.
                uint32_t size_low;
                uint32_t address_low;

                // Define fields for the packed descriptor word.
                union {
                    BitField<0, 2, Attribute> attributes;
                    BitField<2, 3, uint32_t> address_high;
                    BitField<5, 19, uint32_t> reserved;
                    BitField<24, 4, uint32_t> size_high;
                    BitField<28, 4, uint32_t> address_mid;
                };
            };
        } m_data;

    public:
        constexpr MapAliasDescriptor() : m_data{} {}

        MapAliasDescriptor(const void* buffer, size_t _size, Attribute attr = Attribute::Ipc)
            : m_data{} {
            const uint64_t address = reinterpret_cast<uint64_t>(buffer);
            const uint64_t size = static_cast<uint64_t>(_size);
            m_data.size_low = static_cast<uint32_t>(size);
            m_data.address_low = static_cast<uint32_t>(address);
            m_data.attributes.Assign(attr);
            m_data.address_mid.Assign(GetAddressMid(address));
            m_data.size_high.Assign(static_cast<uint32_t>(size >> SizeLowCount));
            m_data.address_high.Assign(GetAddressHigh(address));
        }

        MapAliasDescriptor(const MessageBuffer& buf, int32_t index) : m_data{} {
            buf.Get(index, m_data.raw.data(), 3);
        }

        constexpr uintptr_t GetAddress() const {
            return (static_cast<uint64_t>((m_data.address_high << AddressMidCount) | m_data.address_mid)
                    << AddressLowCount) |
                   m_data.address_low;
        }

        constexpr uintptr_t GetSize() const {
            return (static_cast<uint64_t>(m_data.size_high) << SizeLowCount) | m_data.size_low;
        }

        constexpr Attribute GetAttribute() const {
            return m_data.attributes;
        }

        constexpr const uint32_t* GetData() const {
            return m_data.raw.data();
        }

        static constexpr size_t GetDataSize() {
            return sizeof(m_data);
        }
    };

    class PointerDescriptor {
    private:
        static constexpr uint32_t AddressLowCount = 32;
        static constexpr uint32_t AddressMidCount = 4;

        constexpr uint32_t GetAddressMid(uint64_t address) {
            return static_cast<uint32_t>(address >> AddressLowCount) & ((1u << AddressMidCount) - 1);
        }

        constexpr uint32_t GetAddressHigh(uint64_t address) {
            return static_cast<uint32_t>(address >> (AddressLowCount + AddressMidCount));
        }

    private:
        union {
            std::array<uint32_t, 2> raw;

            struct {
                // Define fields for the packed descriptor word.
                union {
                    BitField<0, 4, uint32_t> index;
                    BitField<4, 2, uint32_t> reserved0;
                    BitField<6, 3, uint32_t> address_high;
                    BitField<9, 3, uint32_t> reserved1;
                    BitField<12, 4, uint32_t> address_mid;
                    BitField<16, 16, uint32_t> size;
                };

                // Define fields for the second word.
                uint32_t address_low;
            };
        } m_data;

    public:
        constexpr PointerDescriptor() : m_data{} {}

        PointerDescriptor(const void* buffer, size_t size, int32_t index) : m_data{} {
            const uint64_t address = reinterpret_cast<uint64_t>(buffer);

            m_data.index.Assign(index);
            m_data.address_high.Assign(GetAddressHigh(address));
            m_data.address_mid.Assign(GetAddressMid(address));
            m_data.size.Assign(static_cast<uint32_t>(size));

            m_data.address_low = static_cast<uint32_t>(address);
        }

        PointerDescriptor(const MessageBuffer& buf, int32_t index) : m_data{} {
            buf.Get(index, m_data.raw.data(), 2);
        }

        constexpr int32_t GetIndex() const {
            return m_data.index;
        }

        constexpr uintptr_t GetAddress() const {
            return (static_cast<uint64_t>((m_data.address_high << AddressMidCount) | m_data.address_mid)
                    << AddressLowCount) |
                   m_data.address_low;
        }

        constexpr size_t GetSize() const {
            return m_data.size;
        }

        constexpr const uint32_t* GetData() const {
            return m_data.raw.data();
        }

        static constexpr size_t GetDataSize() {
            return sizeof(m_data);
        }
    };

    class ReceiveListEntry {
    private:
        static constexpr uint32_t AddressLowCount = 32;

        constexpr uint32_t GetAddressHigh(uint64_t address) {
            return static_cast<uint32_t>(address >> (AddressLowCount));
        }

    private:
        union {
            std::array<uint32_t, 2> raw;

            struct {
                // Define fields for the first word.
                uint32_t address_low;

                // Define fields for the packed descriptor word.
                union {
                    BitField<0, 7, uint32_t> address_high;
                    BitField<7, 9, uint32_t> reserved;
                    BitField<16, 16, uint32_t> size;
                };
            };
        } m_data;

    public:
        constexpr ReceiveListEntry() : m_data{} {}

        ReceiveListEntry(const void* buffer, size_t size) : m_data{} {
            const uint64_t address = reinterpret_cast<uint64_t>(buffer);

            m_data.address_low = static_cast<uint32_t>(address);

            m_data.address_high.Assign(GetAddressHigh(address));
            m_data.size.Assign(static_cast<uint32_t>(size));
        }

        ReceiveListEntry(uint32_t a, uint32_t b) : m_data{{a, b}} {}

        constexpr uintptr_t GetAddress() const {
            return (static_cast<uint64_t>(m_data.address_high) << AddressLowCount) | m_data.address_low;
        }

        constexpr size_t GetSize() const {
            return m_data.size;
        }

        constexpr const uint32_t* GetData() const {
            return m_data.raw.data();
        }

        static constexpr size_t GetDataSize() {
            return sizeof(m_data);
        }
    };

private:
    uint32_t* m_buffer;
    size_t m_size;

public:
    constexpr MessageBuffer(uint32_t* b, size_t sz) : m_buffer(b), m_size(sz) {}
    constexpr explicit MessageBuffer(uint32_t* b) : m_buffer(b), m_size(MessageBufferSize) {}

    constexpr void* GetBufferForDebug() const {
        return m_buffer;
    }

    constexpr size_t GetBufferSize() const {
        return m_size;
    }

    void Get(int32_t index, uint32_t* dst, size_t count) const {
        // Ensure that this doesn't get re-ordered.
        std::atomic_thread_fence(std::memory_order_seq_cst);

        // Get the words.
        static_assert(sizeof(*dst) == sizeof(*m_buffer));

        memcpy(dst, m_buffer + index, count * sizeof(*dst));
    }

    int32_t Set(int32_t index, uint32_t* src, size_t count) const {
        // Ensure that this doesn't get re-ordered.
        std::atomic_thread_fence(std::memory_order_seq_cst);

        // Set the words.
        memcpy(m_buffer + index, src, count * sizeof(*src));

        // Ensure that this doesn't get re-ordered.
        std::atomic_thread_fence(std::memory_order_seq_cst);

        return static_cast<int32_t>(index + count);
    }

    template <typename T>
    const T& GetRaw(int32_t index) const {
        return *reinterpret_cast<const T*>(m_buffer + index);
    }

    template <typename T>
    int32_t SetRaw(int32_t index, const T& val) const {
        *reinterpret_cast<const T*>(m_buffer + index) = val;
        return index + (Common::AlignUp(sizeof(val), sizeof(*m_buffer)) / sizeof(*m_buffer));
    }

    void GetRawArray(int32_t index, void* dst, size_t len) const {
        memcpy(dst, m_buffer + index, len);
    }

    void SetRawArray(int32_t index, const void* src, size_t len) const {
        memcpy(m_buffer + index, src, len);
    }

    void SetNull() const {
        this->Set(MessageHeader());
    }

    int32_t Set(const MessageHeader& hdr) const {
        memcpy(m_buffer, hdr.GetData(), hdr.GetDataSize());
        return static_cast<int32_t>(hdr.GetDataSize() / sizeof(*m_buffer));
    }

    int32_t Set(const SpecialHeader& spc) const {
        const int32_t index = static_cast<int32_t>(MessageHeader::GetDataSize() / sizeof(*m_buffer));
        memcpy(m_buffer + index, spc.GetHeader(), spc.GetHeaderSize());
        return static_cast<int32_t>(index + (spc.GetHeaderSize() / sizeof(*m_buffer)));
    }

    int32_t SetHandle(int32_t index, const Handle& hnd) const {
        memcpy(m_buffer + index, std::addressof(hnd), sizeof(hnd));
        return static_cast<int32_t>(index + (sizeof(hnd) / sizeof(*m_buffer)));
    }

    int32_t SetProcessId(int32_t index, const uint64_t pid) const {
        memcpy(m_buffer + index, std::addressof(pid), sizeof(pid));
        return static_cast<int32_t>(index + (sizeof(pid) / sizeof(*m_buffer)));
    }

    int32_t Set(int32_t index, const MapAliasDescriptor& desc) const {
        memcpy(m_buffer + index, desc.GetData(), desc.GetDataSize());
        return static_cast<int32_t>(index + (desc.GetDataSize() / sizeof(*m_buffer)));
    }

    int32_t Set(int32_t index, const PointerDescriptor& desc) const {
        memcpy(m_buffer + index, desc.GetData(), desc.GetDataSize());
        return static_cast<int32_t>(index + (desc.GetDataSize() / sizeof(*m_buffer)));
    }

    int32_t Set(int32_t index, const ReceiveListEntry& desc) const {
        memcpy(m_buffer + index, desc.GetData(), desc.GetDataSize());
        return static_cast<int32_t>(index + (desc.GetDataSize() / sizeof(*m_buffer)));
    }

    int32_t Set(int32_t index, const uint32_t val) const {
        memcpy(m_buffer + index, std::addressof(val), sizeof(val));
        return static_cast<int32_t>(index + (sizeof(val) / sizeof(*m_buffer)));
    }

    Result GetAsyncResult() const {
        MessageHeader hdr(m_buffer);
        MessageHeader null{};
        if (memcmp(hdr.GetData(), null.GetData(), MessageHeader::GetDataSize()) != 0) [[unlikely]] {
            R_SUCCEED();
        }
        return Result(m_buffer[MessageHeader::GetDataSize() / sizeof(*m_buffer)]);
    }

    void SetAsyncResult(Result res) const {
        const int32_t index = this->Set(MessageHeader());
        const auto value = res.raw;
        memcpy(m_buffer + index, std::addressof(value), sizeof(value));
    }

    uint32_t Get32(int32_t index) const {
        return m_buffer[index];
    }

    uint64_t Get64(int32_t index) const {
        uint64_t value;
        memcpy(std::addressof(value), m_buffer + index, sizeof(value));
        return value;
    }

    uint64_t GetProcessId(int32_t index) const {
        return this->Get64(index);
    }

    Handle GetHandle(int32_t index) const {
        static_assert(sizeof(Handle) == sizeof(*m_buffer));
        return Handle(m_buffer[index]);
    }

    static constexpr int32_t GetSpecialDataIndex(const MessageHeader& hdr, const SpecialHeader& spc) {
        return static_cast<int32_t>((MessageHeader::GetDataSize() / sizeof(uint32_t)) +
                                (spc.GetHeaderSize() / sizeof(uint32_t)));
    }

    static constexpr int32_t GetPointerDescriptorIndex(const MessageHeader& hdr,
                                                   const SpecialHeader& spc) {
        return static_cast<int32_t>(GetSpecialDataIndex(hdr, spc) + (spc.GetDataSize() / sizeof(uint32_t)));
    }

    static constexpr int32_t GetMapAliasDescriptorIndex(const MessageHeader& hdr,
                                                    const SpecialHeader& spc) {
        return GetPointerDescriptorIndex(hdr, spc) +
               static_cast<int32_t>(hdr.GetPointerCount() * PointerDescriptor::GetDataSize() /
                                sizeof(uint32_t));
    }

    static constexpr int32_t GetRawDataIndex(const MessageHeader& hdr, const SpecialHeader& spc) {
        return GetMapAliasDescriptorIndex(hdr, spc) +
               static_cast<int32_t>(hdr.GetMapAliasCount() * MapAliasDescriptor::GetDataSize() /
                                sizeof(uint32_t));
    }

    static constexpr int32_t GetReceiveListIndex(const MessageHeader& hdr, const SpecialHeader& spc) {
        if (const int32_t recv_list_index = hdr.GetReceiveListOffset()) {
            return recv_list_index;
        } else {
            return GetRawDataIndex(hdr, spc) + hdr.GetRawCount();
        }
    }

    static constexpr size_t GetMessageBufferSize(const MessageHeader& hdr,
                                                 const SpecialHeader& spc) {
        // Get the size of the plain message.
        size_t msg_size = GetReceiveListIndex(hdr, spc) * sizeof(uint32_t);

        // Add the size of the receive list.
        const auto count = hdr.GetReceiveListCount();
        switch (count) {
        case MessageHeader::ReceiveListCountType_None:
            break;
        case MessageHeader::ReceiveListCountType_ToMessageBuffer:
            break;
        case MessageHeader::ReceiveListCountType_ToSingleBuffer:
            msg_size += ReceiveListEntry::GetDataSize();
            break;
        default:
            msg_size += (static_cast<int32_t>(count) -
                         static_cast<int32_t>(MessageHeader::ReceiveListCountType_CountOffset)) *
                        ReceiveListEntry::GetDataSize();
            break;
        }

        return msg_size;
    }
};

} // namespace Kernel
