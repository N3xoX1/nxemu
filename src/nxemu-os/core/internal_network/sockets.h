// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <memory>
#include <span>
#include <utility>

#if defined(_WIN32)
#elif !YUZU_UNIX
#error "Platform not implemented"
#endif

#include <cstdint>
#include "core/internal_network/network.h"

// TODO: C++20 Replace std::vector usages with std::span

namespace Network {

struct ProxyPacket;

class SocketBase {
public:
#ifdef YUZU_UNIX
    using SOCKET = int;
    static constexpr SOCKET INVALID_SOCKET = -1;
    static constexpr SOCKET SOCKET_ERROR = -1;
#endif

    struct AcceptResult {
        std::unique_ptr<SocketBase> socket;
        SockAddrIn sockaddr_in;
    };

    SocketBase() = default;
    explicit SocketBase(SOCKET fd_) : fd{fd_} {}
    virtual ~SocketBase() = default;

    YUZU_NON_COPYABLE(SocketBase);
    YUZU_NON_MOVEABLE(SocketBase);

    virtual Errno Initialize(Domain domain, Type type, Protocol protocol) = 0;

    virtual Errno Close() = 0;

    virtual std::pair<AcceptResult, Errno> Accept() = 0;

    virtual Errno Connect(SockAddrIn addr_in) = 0;

    virtual std::pair<SockAddrIn, Errno> GetPeerName() = 0;

    virtual std::pair<SockAddrIn, Errno> GetSockName() = 0;

    virtual Errno Bind(SockAddrIn addr) = 0;

    virtual Errno Listen(int32_t backlog) = 0;

    virtual Errno Shutdown(ShutdownHow how) = 0;

    virtual std::pair<int32_t, Errno> Recv(int flags, std::span<uint8_t> message) = 0;

    virtual std::pair<int32_t, Errno> RecvFrom(int flags, std::span<uint8_t> message, SockAddrIn* addr) = 0;

    virtual std::pair<int32_t, Errno> Send(std::span<const uint8_t> message, int flags) = 0;

    virtual std::pair<int32_t, Errno> SendTo(uint32_t flags, std::span<const uint8_t> message,
                                         const SockAddrIn* addr) = 0;

    virtual Errno SetLinger(bool enable, uint32_t linger) = 0;

    virtual Errno SetReuseAddr(bool enable) = 0;

    virtual Errno SetKeepAlive(bool enable) = 0;

    virtual Errno SetBroadcast(bool enable) = 0;

    virtual Errno SetSndBuf(uint32_t value) = 0;

    virtual Errno SetRcvBuf(uint32_t value) = 0;

    virtual Errno SetSndTimeo(uint32_t value) = 0;

    virtual Errno SetRcvTimeo(uint32_t value) = 0;

    virtual Errno SetNonBlock(bool enable) = 0;

    virtual std::pair<Errno, Errno> GetPendingError() = 0;

    virtual bool IsOpened() const = 0;

    virtual void HandleProxyPacket(const ProxyPacket& packet) = 0;

    [[nodiscard]] SOCKET GetFD() const {
        return fd;
    }

protected:
    SOCKET fd = INVALID_SOCKET;
};

class Socket : public SocketBase {
public:
    Socket() = default;
    explicit Socket(SOCKET fd_) : SocketBase{fd_} {}

    ~Socket() override;

    Socket(Socket&& rhs) noexcept;

    Errno Initialize(Domain domain, Type type, Protocol protocol) override;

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

    std::pair<int32_t, Errno> Send(std::span<const uint8_t> message, int flags) override;

    std::pair<int32_t, Errno> SendTo(uint32_t flags, std::span<const uint8_t> message,
                                 const SockAddrIn* addr) override;

    Errno SetLinger(bool enable, uint32_t linger) override;

    Errno SetReuseAddr(bool enable) override;

    Errno SetKeepAlive(bool enable) override;

    Errno SetBroadcast(bool enable) override;

    Errno SetSndBuf(uint32_t value) override;

    Errno SetRcvBuf(uint32_t value) override;

    Errno SetSndTimeo(uint32_t value) override;

    Errno SetRcvTimeo(uint32_t value) override;

    Errno SetNonBlock(bool enable) override;

    template <typename T>
    Errno SetSockOpt(SOCKET fd, int option, T value);

    std::pair<Errno, Errno> GetPendingError() override;

    template <typename T>
    std::pair<T, Errno> GetSockOpt(SOCKET fd, int option);

    bool IsOpened() const override;

    void HandleProxyPacket(const ProxyPacket& packet) override;

private:
    bool is_non_blocking = false;
};

std::pair<int32_t, Errno> Poll(std::vector<PollFD>& poll_fds, int32_t timeout);

} // namespace Network
