// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <span>
#include <vector>
#include <queue>

#include "yuzu_common/common_funcs.h"
#include "core/internal_network/sockets.h"
#include "network/room_member.h"

namespace Network {

class RoomNetwork;

class ProxySocket : public SocketBase {
public:
    explicit ProxySocket(RoomNetwork& room_network_) noexcept;
    ~ProxySocket() override;

    void HandleProxyPacket(const ProxyPacket& packet) override;

    Errno Initialize(Domain domain, Type type, Protocol socket_protocol) override;

    Errno Close() override;

    std::pair<AcceptResult, Errno> Accept() override;

    Errno Connect(SockAddrIn addr_in) override;

    std::pair<SockAddrIn, Errno> GetPeerName() override;

    std::pair<SockAddrIn, Errno> GetSockName() override;

    Errno Bind(SockAddrIn addr) override;

    Errno Listen(int32_t backlog) override;

    Errno Shutdown(ShutdownHow how) override;

    std::pair<int32_t, Errno> Recv(int flags, std::span<uint8_t> message) override;

    std::pair<int32_t, Errno> RecvFrom(int flags, std::span<uint8_t> message, SockAddrIn* addr) override;

    std::pair<int32_t, Errno> ReceivePacket(int flags, std::span<uint8_t> message, SockAddrIn* addr,
                                        std::size_t max_length);

    std::pair<int32_t, Errno> Send(std::span<const uint8_t> message, int flags) override;

    void SendPacket(ProxyPacket& packet);

    std::pair<int32_t, Errno> SendTo(uint32_t flags, std::span<const uint8_t> message,
                                 const SockAddrIn* addr) override;

    Errno SetLinger(bool enable, uint32_t linger) override;

    Errno SetReuseAddr(bool enable) override;

    Errno SetBroadcast(bool enable) override;

    Errno SetKeepAlive(bool enable) override;

    Errno SetSndBuf(uint32_t value) override;

    Errno SetRcvBuf(uint32_t value) override;

    Errno SetSndTimeo(uint32_t value) override;

    Errno SetRcvTimeo(uint32_t value) override;

    Errno SetNonBlock(bool enable) override;

    template <typename T>
    Errno SetSockOpt(SOCKET fd, int option, T value);

    std::pair<Errno, Errno> GetPendingError() override;

    bool IsOpened() const override;

private:
    bool broadcast = false;
    bool closed = false;
    uint32_t send_timeout = 0;
    uint32_t receive_timeout = 0;
    bool is_bound = false;
    SockAddrIn local_endpoint{};
    bool blocking = true;
    std::queue<ProxyPacket> received_packets;
    Protocol protocol;

    std::mutex packets_mutex;

    RoomNetwork& room_network;
};

} // namespace Network
