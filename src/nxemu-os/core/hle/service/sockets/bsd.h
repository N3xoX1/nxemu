// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include <cstdint>
#include "common/expected.h"
#include "yuzu_common/socket_types.h"
#include "core/hle/service/service.h"
#include "core/hle/service/sockets/sockets.h"
#include "network/network.h"

namespace Core {
class System;
}

namespace Common {
class StateArchive;
}

namespace Network {
class SocketBase;
class Socket;
} // namespace Network

namespace Service::Sockets {

class BSD final : public ServiceFramework<BSD> {
public:
    explicit BSD(Core::System& system_, const char* name);
    ~BSD() override;

    // These methods are called from SSL; the first two are also called from
    // this class for the corresponding IPC methods.
    // On the real device, the SSL service makes IPC calls to this service.
    Common::Expected<int32_t, Errno> DuplicateSocketImpl(int32_t fd);
    Errno CloseImpl(int32_t fd);
    std::optional<std::shared_ptr<Network::SocketBase>> GetSocket(int32_t fd);

    void Serialize(SaveState::Archive& ar);
    void ForgetRequest(const HLERequestContext& ctx) override;

private:
    class EventFdEntry;

    /// Maximum number of file descriptors
    static constexpr size_t MAX_FD = 128;

    /// What the game did to make a socket, to make it again when a save state is loaded.
    struct SocketSetup {
        void Serialize(Common::StateArchive& ar);

        Domain domain{};
        Type type{};
        Protocol protocol{};
        std::map<OptName, std::vector<uint8_t>> options;
        std::optional<SockAddrIn> bound_address;
        std::optional<int32_t> backlog;
        /// It talks to another machine, which a state cannot bring back.
        bool is_connected = false;
    };

    struct FileDescriptor {
        std::shared_ptr<Network::SocketBase> socket;
        SocketSetup setup;
        std::shared_ptr<EventFdEntry> event_fd;
        int32_t flags = 0;
        bool is_connection_based = false;
        /// Socket of a multiplayer room (LAN emulation), not a host socket.
        bool is_room_proxy = false;
    };

    struct PollWork {
        void Execute(BSD* bsd);
        void Response(HLERequestContext& ctx);

        int32_t nfds;
        int32_t timeout;
        std::span<const uint8_t> read_buffer;
        std::vector<uint8_t> write_buffer;
        int32_t ret{};
        Errno bsd_errno{};
    };

    struct AcceptWork {
        void Execute(BSD* bsd);
        void Response(HLERequestContext& ctx);

        int32_t fd;
        std::vector<uint8_t> write_buffer;
        int32_t ret{};
        Errno bsd_errno{};
    };

    struct ConnectWork {
        void Execute(BSD* bsd);
        void Response(HLERequestContext& ctx);

        int32_t fd;
        std::span<const uint8_t> addr;
        Errno bsd_errno{};
    };

    struct RecvWork {
        void Execute(BSD* bsd);
        void Response(HLERequestContext& ctx);

        int32_t fd;
        uint32_t flags;
        std::vector<uint8_t> message;
        int32_t ret{};
        Errno bsd_errno{};
    };

    struct RecvFromWork {
        void Execute(BSD* bsd);
        void Response(HLERequestContext& ctx);

        int32_t fd;
        uint32_t flags;
        std::vector<uint8_t> message;
        std::vector<uint8_t> addr;
        int32_t ret{};
        Errno bsd_errno{};
    };

    struct SendWork {
        void Execute(BSD* bsd);
        void Response(HLERequestContext& ctx);

        int32_t fd;
        uint32_t flags;
        std::span<const uint8_t> message;
        int32_t ret{};
        Errno bsd_errno{};
    };

    struct SendToWork {
        void Execute(BSD* bsd);
        void Response(HLERequestContext& ctx);

        int32_t fd;
        uint32_t flags;
        std::span<const uint8_t> message;
        std::span<const uint8_t> addr;
        int32_t ret{};
        Errno bsd_errno{};
    };

    void RegisterClient(HLERequestContext& ctx);
    void StartMonitoring(HLERequestContext& ctx);
    void Socket(HLERequestContext& ctx);
    void Select(HLERequestContext& ctx);
    void Poll(HLERequestContext& ctx);
    void Accept(HLERequestContext& ctx);
    void Bind(HLERequestContext& ctx);
    void Connect(HLERequestContext& ctx);
    void GetPeerName(HLERequestContext& ctx);
    void GetSockName(HLERequestContext& ctx);
    void GetSockOpt(HLERequestContext& ctx);
    void Listen(HLERequestContext& ctx);
    void Fcntl(HLERequestContext& ctx);
    void SetSockOpt(HLERequestContext& ctx);
    void Shutdown(HLERequestContext& ctx);
    void Recv(HLERequestContext& ctx);
    void RecvFrom(HLERequestContext& ctx);
    void Send(HLERequestContext& ctx);
    void SendTo(HLERequestContext& ctx);
    void Write(HLERequestContext& ctx);
    void Read(HLERequestContext& ctx);
    void Close(HLERequestContext& ctx);
    void DuplicateSocket(HLERequestContext& ctx);
    void EventFd(HLERequestContext& ctx);

    template <typename Work>
    void ExecuteWork(HLERequestContext& ctx, Work work);

    std::pair<int32_t, Errno> SocketImpl(Domain domain, Type type, Protocol protocol);
    Errno MakeSocket(FileDescriptor& descriptor, Domain domain, Type type, Protocol protocol);
    void SerializeSocket(SaveState::Archive& ar, int32_t fd);
    std::pair<int32_t, Errno> PollImpl(std::vector<uint8_t>& write_buffer, std::span<const uint8_t> read_buffer,
                                   int32_t nfds, int32_t timeout);
    std::pair<int32_t, Errno> PollEventFdImpl(std::vector<uint8_t>& write_buffer,
                                          std::span<const uint8_t> read_buffer, int32_t nfds);
    static bool IsBlockedByAirplaneMode(const FileDescriptor& descriptor, const SockAddrIn& addr);
    bool PollSetContainsEventFd(std::span<const uint8_t> read_buffer, int32_t nfds) const;
    bool PollSetContainsHostSocket(std::span<const uint8_t> read_buffer, int32_t nfds) const;
    std::pair<int32_t, Errno> SelectImpl(std::array<std::vector<uint8_t>, 3>& sets, int32_t nfds, int32_t timeout,
                                     bool& wait_for_event_fd);

    struct DeferredPollState {
        std::vector<uint8_t> read_buffer;
        std::optional<std::chrono::steady_clock::time_point> deadline;
    };

    std::mutex deferred_poll_mutex;
    std::map<const HLERequestContext*, DeferredPollState> deferred_polls;

    struct DeferredSelectState {
        std::array<std::vector<uint8_t>, 3> sets;
        std::optional<std::chrono::steady_clock::time_point> deadline;
    };
    std::map<const HLERequestContext*, DeferredSelectState> deferred_selects;
    std::pair<int32_t, Errno> AcceptImpl(int32_t fd, std::vector<uint8_t>& write_buffer);
    Errno BindImpl(int32_t fd, std::span<const uint8_t> addr);
    Errno ConnectImpl(int32_t fd, std::span<const uint8_t> addr);
    Errno GetPeerNameImpl(int32_t fd, std::vector<uint8_t>& write_buffer);
    Errno GetSockNameImpl(int32_t fd, std::vector<uint8_t>& write_buffer);
    Errno ListenImpl(int32_t fd, int32_t backlog);
    std::pair<int32_t, Errno> FcntlImpl(int32_t fd, FcntlCmd cmd, int32_t arg);
    Errno GetSockOptImpl(int32_t fd, uint32_t level, OptName optname, std::vector<uint8_t>& optval);
    Errno SetSockOptImpl(int32_t fd, uint32_t level, OptName optname, std::span<const uint8_t> optval);
    Errno ShutdownImpl(int32_t fd, int32_t how);
    std::pair<int32_t, Errno> RecvImpl(int32_t fd, uint32_t flags, std::vector<uint8_t>& message);
    std::pair<int32_t, Errno> RecvFromImpl(int32_t fd, uint32_t flags, std::vector<uint8_t>& message,
                                       std::vector<uint8_t>& addr);
    std::pair<int32_t, Errno> SendImpl(int32_t fd, uint32_t flags, std::span<const uint8_t> message);
    std::pair<int32_t, Errno> SendToImpl(int32_t fd, uint32_t flags, std::span<const uint8_t> message,
                                     std::span<const uint8_t> addr);

    /// Takes a free descriptor. Several host threads serve the sockets: a descriptor that is only
    /// looked up here could be given twice.
    int32_t AllocateFileDescriptorHandle();
    bool IsFileDescriptorValid(int32_t fd) const noexcept;
    bool IsSocketDescriptorValid(int32_t fd) const noexcept;

    void BuildErrnoResponse(HLERequestContext& ctx, Errno bsd_errno) const noexcept;

    std::mutex file_descriptors_mutex;
    std::array<std::optional<FileDescriptor>, MAX_FD> file_descriptors;

    Network::RoomNetwork& room_network;

    /// Callback to parse and handle a received wifi packet.
    void OnProxyPacketReceived(const Network::ProxyPacket& packet);

    // Callback identifier for the OnProxyPacketReceived event.
    Network::RoomMember::CallbackHandle<Network::ProxyPacket> proxy_packet_received;

protected:
    virtual std::unique_lock<std::mutex> LockService() override;
};

class BSDCFG final : public ServiceFramework<BSDCFG> {
public:
    explicit BSDCFG(Core::System& system_);
    ~BSDCFG() override;
};

} // namespace Service::Sockets
