// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <fmt/format.h>

#include "yuzu_common/common_funcs.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace Service::LDN {

constexpr size_t SsidLengthMax = 32;
constexpr size_t AdvertiseDataSizeMax = 384;
constexpr size_t UserNameBytesMax = 32;
constexpr int NodeCountMax = 8;
constexpr int StationCountMax = NodeCountMax - 1;
constexpr size_t PassphraseLengthMax = 64;

enum class SecurityMode : uint16_t {
    All,
    Retail,
    Debug,
};

enum class NodeStateChange : uint8_t {
    None,
    Connect,
    Disconnect,
    DisconnectAndConnect,
};

DECLARE_ENUM_FLAG_OPERATORS(NodeStateChange)

enum class ScanFilterFlag : uint32_t {
    None = 0,
    LocalCommunicationId = 1 << 0,
    SessionId = 1 << 1,
    NetworkType = 1 << 2,
    Ssid = 1 << 4,
    SceneId = 1 << 5,
    IntentId = LocalCommunicationId | SceneId,
    NetworkId = IntentId | SessionId,
};

enum class NetworkType : uint32_t {
    None,
    General,
    Ldn,
    All,
};

enum class PackedNetworkType : uint8_t {
    None,
    General,
    Ldn,
    All,
};

enum class State : uint32_t {
    None,
    Initialized,
    AccessPointOpened,
    AccessPointCreated,
    StationOpened,
    StationConnected,
    Error,
};

enum class DisconnectReason : int16_t {
    Unknown = -1,
    None,
    DisconnectedByUser,
    DisconnectedBySystem,
    DestroyedByUser,
    DestroyedBySystem,
    Rejected,
    SignalLost,
};

enum class NetworkError {
    Unknown = -1,
    None = 0,
    PortUnreachable,
    TooManyPlayers,
    VersionTooLow,
    VersionTooHigh,
    ConnectFailure,
    ConnectNotFound,
    ConnectTimeout,
    ConnectRejected,
    RejectFailed,
};

enum class AcceptPolicy : uint8_t {
    AcceptAll,
    RejectAll,
    BlackList,
    WhiteList,
};

enum class WifiChannel : int16_t {
    Default = 0,
    Wifi24_1 = 1,
    Wifi24_6 = 6,
    Wifi24_11 = 11,
    Wifi50_36 = 36,
    Wifi50_40 = 40,
    Wifi50_44 = 44,
    Wifi50_48 = 48,
};

enum class LinkLevel : int8_t {
    Bad,
    Low,
    Good,
    Excellent,
};

enum class NodeStatus : uint8_t {
    Disconnected,
    Connected,
};

enum class WirelessControllerRestriction : uint32_t {
    None,
    Default,
};

struct ConnectOption {
    union {
        uint32_t raw;
    };
};
static_assert(sizeof(ConnectOption) == 0x4, "ConnectOption is an invalid size");

struct NodeLatestUpdate {
    NodeStateChange state_change;
    INSERT_PADDING_BYTES(0x7); // Unknown
};
static_assert(sizeof(NodeLatestUpdate) == 0x8, "NodeLatestUpdate is an invalid size");

struct SessionId {
    uint64_t high;
    uint64_t low;

    bool operator==(const SessionId&) const = default;
};
static_assert(sizeof(SessionId) == 0x10, "SessionId is an invalid size");

struct IntentId {
    uint64_t local_communication_id;
    INSERT_PADDING_BYTES_NOINIT(0x2); // Reserved
    uint16_t scene_id;
    INSERT_PADDING_BYTES_NOINIT(0x4); // Reserved
};
static_assert(sizeof(IntentId) == 0x10, "IntentId is an invalid size");

struct NetworkId {
    IntentId intent_id;
    SessionId session_id;
};
static_assert(sizeof(NetworkId) == 0x20, "NetworkId is an invalid size");

struct Ssid {
    uint8_t length;
    std::array<char, SsidLengthMax + 1> raw;

    Ssid() = default;

    constexpr explicit Ssid(std::string_view data) {
        length = static_cast<uint8_t>(std::min(data.size(), SsidLengthMax));
        raw = {};
        data.copy(raw.data(), length);
        raw[length] = 0;
    }

    std::string GetStringValue() const {
        // It can come from the network, without its terminator.
        return std::string(raw.begin(), std::find(raw.begin(), raw.end(), '\0'));
    }

    bool operator==(const Ssid& b) const {
        return (length == b.length) && (std::memcmp(raw.data(), b.raw.data(), length) == 0);
    }

    bool operator!=(const Ssid& b) const {
        return !operator==(b);
    }
};
static_assert(sizeof(Ssid) == 0x22, "Ssid is an invalid size");

using Ipv4Address = std::array<uint8_t, 4>;
static_assert(sizeof(Ipv4Address) == 0x4, "Ipv4Address is an invalid size");

struct MacAddress {
    std::array<uint8_t, 6> raw;

    friend bool operator==(const MacAddress& lhs, const MacAddress& rhs) = default;
};
static_assert(sizeof(MacAddress) == 0x6, "MacAddress is an invalid size");

struct MACAddressHash {
    size_t operator()(const MacAddress& address) const {
        uint64_t value{};
        std::memcpy(&value, address.raw.data(), sizeof(address.raw));
        return value;
    }
};

struct ScanFilter {
    NetworkId network_id;
    NetworkType network_type;
    MacAddress mac_address;
    Ssid ssid;
    INSERT_PADDING_BYTES(0x10);
    ScanFilterFlag flag;
};
static_assert(sizeof(ScanFilter) == 0x60, "ScanFilter is an invalid size");

struct CommonNetworkInfo {
    MacAddress bssid;
    Ssid ssid;
    WifiChannel channel;
    LinkLevel link_level;
    PackedNetworkType network_type;
    INSERT_PADDING_BYTES_NOINIT(0x4);
};
static_assert(sizeof(CommonNetworkInfo) == 0x30, "CommonNetworkInfo is an invalid size");

struct NodeInfo {
    Ipv4Address ipv4_address;
    MacAddress mac_address;
    int8_t node_id;
    uint8_t is_connected;
    std::array<uint8_t, UserNameBytesMax + 1> user_name;
    INSERT_PADDING_BYTES_NOINIT(0x1); // Reserved
    int16_t local_communication_version;
    INSERT_PADDING_BYTES_NOINIT(0x10); // Reserved
};
static_assert(sizeof(NodeInfo) == 0x40, "NodeInfo is an invalid size");

struct LdnNetworkInfo {
    std::array<uint8_t, 0x10> security_parameter;
    SecurityMode security_mode;
    AcceptPolicy station_accept_policy;
    uint8_t has_action_frame;
    INSERT_PADDING_BYTES_NOINIT(0x2); // Padding
    uint8_t node_count_max;
    uint8_t node_count;
    std::array<NodeInfo, NodeCountMax> nodes;
    INSERT_PADDING_BYTES_NOINIT(0x2); // Reserved
    uint16_t advertise_data_size;
    std::array<uint8_t, AdvertiseDataSizeMax> advertise_data;
    INSERT_PADDING_BYTES_NOINIT(0x8C); // Reserved
    uint64_t random_authentication_id;
};
static_assert(sizeof(LdnNetworkInfo) == 0x430, "LdnNetworkInfo is an invalid size");

struct NetworkInfo {
    NetworkId network_id;
    CommonNetworkInfo common;
    LdnNetworkInfo ldn;
};
static_assert(sizeof(NetworkInfo) == 0x480, "NetworkInfo is an invalid size");
static_assert(std::is_trivial_v<NetworkInfo>, "NetworkInfo type must be trivially copyable.");

struct SecurityConfig {
    SecurityMode security_mode;
    uint16_t passphrase_size;
    std::array<uint8_t, PassphraseLengthMax> passphrase;
};
static_assert(sizeof(SecurityConfig) == 0x44, "SecurityConfig is an invalid size");

struct UserConfig {
    std::array<uint8_t, UserNameBytesMax + 1> user_name;
    INSERT_PADDING_BYTES(0xF); // Reserved
};
static_assert(sizeof(UserConfig) == 0x30, "UserConfig is an invalid size");

#pragma pack(push, 4)
struct ConnectRequest {
    SecurityConfig security_config;
    UserConfig user_config;
    uint32_t local_communication_version;
    uint32_t option_unknown;
    NetworkInfo network_info;
};
static_assert(sizeof(ConnectRequest) == 0x4FC, "ConnectRequest is an invalid size");
#pragma pack(pop)

struct SecurityParameter {
    std::array<uint8_t, 0x10> data; // Data, used with the same key derivation as SecurityConfig
    SessionId session_id;
};
static_assert(sizeof(SecurityParameter) == 0x20, "SecurityParameter is an invalid size");

struct NetworkConfig {
    IntentId intent_id;
    WifiChannel channel;
    uint8_t node_count_max;
    INSERT_PADDING_BYTES(0x1); // Reserved
    uint16_t local_communication_version;
    INSERT_PADDING_BYTES(0xA); // Reserved
};
static_assert(sizeof(NetworkConfig) == 0x20, "NetworkConfig is an invalid size");

struct AddressEntry {
    Ipv4Address ipv4_address;
    MacAddress mac_address;
    INSERT_PADDING_BYTES(0x2); // Reserved
};
static_assert(sizeof(AddressEntry) == 0xC, "AddressEntry is an invalid size");

struct AddressList {
    std::array<AddressEntry, 0x8> addresses;
};
static_assert(sizeof(AddressList) == 0x60, "AddressList is an invalid size");

struct GroupInfo {
    std::array<uint8_t, 0x200> info;
};

struct CreateNetworkConfig {
    SecurityConfig security_config;
    UserConfig user_config;
    INSERT_PADDING_BYTES(0x4);
    NetworkConfig network_config;
};
static_assert(sizeof(CreateNetworkConfig) == 0x98, "CreateNetworkConfig is an invalid size");

#pragma pack(push, 4)
struct CreateNetworkConfigPrivate {
    SecurityConfig security_config;
    SecurityParameter security_parameter;
    UserConfig user_config;
    INSERT_PADDING_BYTES(0x4);
    NetworkConfig network_config;
};
#pragma pack(pop)
static_assert(sizeof(CreateNetworkConfigPrivate) == 0xB8,
              "CreateNetworkConfigPrivate is an invalid size");

struct ConnectNetworkData {
    SecurityConfig security_config;
    UserConfig user_config;
    int32_t local_communication_version;
    ConnectOption option;
};
static_assert(sizeof(ConnectNetworkData) == 0x7c, "ConnectNetworkData is an invalid size");

} // namespace Service::LDN
