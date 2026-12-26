// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <optional>

#include "yuzu_common/common_funcs.h"
#include <array>
#include <cstdint>

namespace Core {
class System;
}

namespace Service::Sockets {

enum class Errno : uint32_t {
    SUCCESS = 0,
    BADF = 9,
    AGAIN = 11,
    INVAL = 22,
    MFILE = 24,
    PIPE = 32,
    MSGSIZE = 90,
    AFNOSUPPORT = 97,
    NETUNREACH = 101,
    CONNABORTED = 103,
    CONNRESET = 104,
    NOTCONN = 107,
    TIMEDOUT = 110,
    CONNREFUSED = 111,
    INPROGRESS = 115,
};

enum class GetAddrInfoError : int32_t {
    SUCCESS = 0,
    ADDRFAMILY = 1,
    AGAIN = 2,
    BADFLAGS = 3,
    FAIL = 4,
    FAMILY = 5,
    MEMORY = 6,
    NODATA = 7,
    NONAME = 8,
    SERVICE = 9,
    SOCKTYPE = 10,
    SYSTEM = 11,
    BADHINTS = 12,
    PROTOCOL = 13,
    OVERFLOW_ = 14, // avoid name collision with Windows macro
    OTHER = 15,
};

enum class Domain : uint32_t {
    Unspecified = 0,
    INET = 2,
};

enum class Type : uint32_t {
    Unspecified = 0,
    STREAM = 1,
    DGRAM = 2,
    RAW = 3,
    SEQPACKET = 5,
};

enum class Protocol : uint32_t {
    Unspecified = 0,
    ICMP = 1,
    TCP = 6,
    UDP = 17,
};

enum class SocketLevel : uint32_t {
    SOCKET = 0xffff, // i.e. SOL_SOCKET
};

enum class OptName : uint32_t {
    REUSEADDR = 0x4,
    KEEPALIVE = 0x8,
    BROADCAST = 0x20,
    LINGER = 0x80,
    SNDBUF = 0x1001,
    RCVBUF = 0x1002,
    SNDTIMEO = 0x1005,
    RCVTIMEO = 0x1006,
    ERROR_ = 0x1007,   // avoid name collision with Windows macro
    NOSIGPIPE = 0x800, // at least according to libnx
};

enum class ShutdownHow : int32_t {
    RD = 0,
    WR = 1,
    RDWR = 2,
};

enum class FcntlCmd : int32_t {
    GETFL = 3,
    SETFL = 4,
};

struct SockAddrIn {
    uint8_t len;
    uint8_t family;
    uint16_t portno;
    std::array<uint8_t, 4> ip;
    std::array<uint8_t, 8> zeroes;
};

enum class PollEvents : uint16_t {
    // Using Pascal case because IN is a macro on Windows.
    In = 1 << 0,
    Pri = 1 << 1,
    Out = 1 << 2,
    Err = 1 << 3,
    Hup = 1 << 4,
    Nval = 1 << 5,
    RdNorm = 1 << 6,
    RdBand = 1 << 7,
    WrBand = 1 << 8,
};

DECLARE_ENUM_FLAG_OPERATORS(PollEvents);

struct PollFD {
    int32_t fd;
    PollEvents events;
    PollEvents revents;
};

struct Timeval {
    int64_t sec;
    int64_t usec;
};
static_assert(sizeof(Timeval) == 0x10);

struct Linger {
    uint32_t onoff;
    uint32_t linger;
};

void LoopProcess(Core::System& system);

/// False in airplane mode (NXEmu setting or the guest's own switch): the guest sees no
/// internet in NIFM, DNS and new socket connections. Safe to call from any thread.
bool IsInternetAccessEnabled();
void SetGuestWirelessEnabled(bool enabled);

// Wake deferred BSD requests without blocking a BSD host worker.
bool IsBsdDeferralEnabled();
void SignalBsdDeferral();
void RegisterBsdDeferredPoll(
    const void* request_key,
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt);
void UnregisterBsdDeferredPoll(const void* request_key);

} // namespace Service::Sockets
