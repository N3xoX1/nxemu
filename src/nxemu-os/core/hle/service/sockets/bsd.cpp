// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "module_common/assert_format.h"
#include "yuzu_common/socket_types.h"
#include "core/core.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"
#include "core/internal_network/socket_proxy.h"
#include "core/internal_network/sockets.h"
#include "core/save_state/archive.h"
#include "network/network.h"

using Common::Expected;
using Common::Unexpected;

template <>
inline constexpr bool Common::IsStatePlain<Service::Sockets::SockAddrIn> = true;

namespace Service::Sockets {

class BSD::EventFdEntry {
public:
    EventFdEntry(uint64_t initial_value_, bool semaphore_, bool nonblocking_)
        : counter{initial_value_}, semaphore{semaphore_}, nonblocking{nonblocking_} {}

    std::pair<int32_t, Errno> Read(std::span<uint8_t> buffer) {
        if (buffer.size() < sizeof(uint64_t)) {
            return {-1, Errno::INVAL};
        }

        std::scoped_lock lock{mutex};
        if (counter == 0) {
            // Blocking EventFd reads are intentionally not implemented here; returning EAGAIN
            // avoids blocking a BSD host worker.
            if (!nonblocking && !warned_blocking_read) {
                LOG_WARNING(Service,
                            "Blocking EventFd read is not implemented; returning EAGAIN");
                warned_blocking_read = true;
            }
            return {-1, Errno::AGAIN};
        }

        const uint64_t value = semaphore ? 1 : counter;
        counter -= value;
        std::memcpy(buffer.data(), &value, sizeof(value));
        return {static_cast<int32_t>(sizeof(value)), Errno::SUCCESS};
    }

    std::pair<int32_t, Errno> Write(std::span<const uint8_t> buffer) {
        if (buffer.size() < sizeof(uint64_t)) {
            return {-1, Errno::INVAL};
        }

        uint64_t value{};
        std::memcpy(&value, buffer.data(), sizeof(value));
        if (value > MaxCounter) {
            return {-1, Errno::INVAL};
        }

        std::scoped_lock lock{mutex};
        if (counter > MaxCounter - value) {
            // Same policy as Read(): do not block a BSD worker.
            if (!nonblocking && !warned_blocking_write) {
                LOG_WARNING(Service,
                            "Blocking EventFd write is not implemented; returning EAGAIN");
                warned_blocking_write = true;
            }
            return {-1, Errno::AGAIN};
        }

        counter += value;
        return {static_cast<int32_t>(sizeof(value)), Errno::SUCCESS};
    }

    PollEvents GetPollEvents(PollEvents requested) const {
        std::scoped_lock lock{mutex};
        PollEvents result{};
        if (counter != 0 && True(requested & PollEvents::In)) {
            result |= PollEvents::In;
        }
        if (counter != MaxCounter && True(requested & PollEvents::Out)) {
            result |= PollEvents::Out;
        }
        return result;
    }

    int32_t GetStatusFlags() const {
        std::scoped_lock lock{mutex};
        return nonblocking ? static_cast<int32_t>(Network::FLAG_O_NONBLOCK) : 0;
    }

    void SetNonBlocking(bool enable) {
        std::scoped_lock lock{mutex};
        nonblocking = enable;
    }

    void Serialize(Common::StateArchive& ar) {
        std::scoped_lock lock{mutex};
        ar(counter, semaphore, nonblocking);
    }

    static constexpr uint64_t MaxCounter = std::numeric_limits<uint64_t>::max() - 1;

private:
    mutable std::mutex mutex;
    uint64_t counter;
    bool semaphore;
    bool nonblocking;
    bool warned_blocking_read{};
    bool warned_blocking_write{};
};

namespace {

bool IsConnectionBased(Type type) {
    switch (type) {
    case Type::STREAM:
        return true;
    case Type::DGRAM:
        return false;
    default:
        UNIMPLEMENTED_MSG("Unimplemented type={}", type);
        return false;
    }
}

template <typename T>
T GetValue(std::span<const uint8_t> buffer) {
    T t{};
    std::memcpy(&t, buffer.data(), std::min(sizeof(T), buffer.size()));
    return t;
}

template <typename T>
void PutValue(std::span<uint8_t> buffer, const T& t) {
    std::memcpy(buffer.data(), &t, std::min(sizeof(T), buffer.size()));
}

/// A timeout is a timeval, as on FreeBSD. Milliseconds in 4 bytes are taken too.
std::optional<uint32_t> TimeoutFromGuest(std::span<const uint8_t> optval) {
    if (optval.size() == sizeof(uint32_t)) {
        return GetValue<uint32_t>(optval);
    }
    if (optval.size() != sizeof(Timeval)) {
        return std::nullopt;
    }
    const auto timeval = GetValue<Timeval>(optval);
    if (timeval.sec < 0 || timeval.usec < 0 || timeval.usec >= 1'000'000) {
        return std::nullopt;
    }
    constexpr uint32_t TimeoutMax = (std::numeric_limits<uint32_t>::max)();
    if (timeval.sec >= TimeoutMax / 1000) {
        return TimeoutMax;
    }
    // Rounded up: a timeout under a millisecond must not become 0, which means none.
    return static_cast<uint32_t>(timeval.sec * 1000 + (timeval.usec + 999) / 1000);
}

} // Anonymous namespace

void BSD::PollWork::Execute(BSD* bsd) {
    std::tie(ret, bsd_errno) = bsd->PollImpl(write_buffer, read_buffer, nfds, timeout);
}

void BSD::PollWork::Response(HLERequestContext& ctx) {
    if (write_buffer.size() > 0) {
        ctx.WriteBuffer(write_buffer);
    }

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD::AcceptWork::Execute(BSD* bsd) {
    std::tie(ret, bsd_errno) = bsd->AcceptImpl(fd, write_buffer);
}

void BSD::AcceptWork::Response(HLERequestContext& ctx) {
    if (write_buffer.size() > 0) {
        ctx.WriteBuffer(write_buffer);
    }

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
    rb.Push<uint32_t>(static_cast<uint32_t>(write_buffer.size()));
}

void BSD::ConnectWork::Execute(BSD* bsd) {
    bsd_errno = bsd->ConnectImpl(fd, addr);
}

void BSD::ConnectWork::Response(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(bsd_errno == Errno::SUCCESS ? 0 : -1);
    rb.PushEnum(bsd_errno);
}

void BSD::RecvWork::Execute(BSD* bsd) {
    std::tie(ret, bsd_errno) = bsd->RecvImpl(fd, flags, message);
}

void BSD::RecvWork::Response(HLERequestContext& ctx) {
    ctx.WriteBuffer(message);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD::RecvFromWork::Execute(BSD* bsd) {
    std::tie(ret, bsd_errno) = bsd->RecvFromImpl(fd, flags, message, addr);
}

void BSD::RecvFromWork::Response(HLERequestContext& ctx) {
    ctx.WriteBuffer(message, 0);
    if (!addr.empty()) {
        ctx.WriteBuffer(addr, 1);
    }

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
    rb.Push<uint32_t>(static_cast<uint32_t>(addr.size()));
}

void BSD::SendWork::Execute(BSD* bsd) {
    std::tie(ret, bsd_errno) = bsd->SendImpl(fd, flags, message);
}

void BSD::SendWork::Response(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD::SendToWork::Execute(BSD* bsd) {
    std::tie(ret, bsd_errno) = bsd->SendToImpl(fd, flags, message, addr);
}

void BSD::SendToWork::Response(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD::RegisterClient(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 3};

    rb.Push(ResultSuccess);
    rb.Push<int32_t>(0); // bsd errno
}

void BSD::StartMonitoring(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 2};

    rb.Push(ResultSuccess);
}

void BSD::Socket(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const uint32_t domain = rp.Pop<uint32_t>();
    const uint32_t type = rp.Pop<uint32_t>();
    const uint32_t protocol = rp.Pop<uint32_t>();

    LOG_DEBUG(Service, "called. domain={} type={} protocol={}", domain, type, protocol);

    const auto [fd, bsd_errno] = SocketImpl(static_cast<Domain>(domain), static_cast<Type>(type),
                                            static_cast<Protocol>(protocol));

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(fd);
    rb.PushEnum(bsd_errno);
}

void BSD::Select(HLERequestContext& ctx) {
    struct SelectParameters {
        int32_t nfds;
        uint32_t padding;
        int64_t timeout_sec;
        int64_t timeout_usec;
        bool null_timeout;
    };
    IPC::RequestParser rp{ctx};
    const auto params = rp.PopRaw<SelectParameters>();

    const auto respond = [&ctx](int32_t ret, Errno bsd_errno) {
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<int32_t>(ret);
        rb.PushEnum(bsd_errno);
    };

    // -1 waits forever. Partial milliseconds round up: select() used as a short sleep must not
    // turn into a busy loop.
    int32_t timeout_ms = -1;
    if (!params.null_timeout) {
        if (params.timeout_sec < 0 || params.timeout_usec < 0 || params.timeout_usec >= 1'000'000) {
            respond(-1, Errno::INVAL);
            return;
        }
        const int64_t max_sec = std::numeric_limits<int32_t>::max() / 1000;
        const int64_t ms = params.timeout_sec >= max_sec
                           ? std::numeric_limits<int32_t>::max()
                           : params.timeout_sec * 1000 + (params.timeout_usec + 999) / 1000;
        timeout_ms = static_cast<int32_t>(std::min<int64_t>(ms, std::numeric_limits<int32_t>::max()));
    }

    // readfds, writefds and exceptfds come as three input buffers and go back as three output
    // buffers. A missing set has a zero-size buffer. A deferred request replays its first snapshot.
    std::array<std::vector<uint8_t>, 3> requested_sets;
    std::optional<std::chrono::steady_clock::time_point> deadline;
    bool was_deferred = false;
    {
        std::scoped_lock lock{deferred_poll_mutex};
        if (const auto it = deferred_selects.find(&ctx); it != deferred_selects.end()) {
            requested_sets = it->second.sets;
            deadline = it->second.deadline;
            was_deferred = true;
        }
    }
    if (!was_deferred) {
        for (size_t i = 0; i < requested_sets.size(); ++i) {
            if (ctx.CanReadBuffer(i)) {
                const auto buffer = ctx.ReadBuffer(i);
                requested_sets[i].assign(buffer.begin(), buffer.end());
            }
        }
    }

    auto sets = requested_sets;
    bool wait_for_event_fd = false;
    auto [ret, bsd_errno] = SelectImpl(sets, params.nfds, timeout_ms, wait_for_event_fd);
    LOG_DEBUG(Service, "called. nfds={} timeout={} ret={} errno={} deferred={}", params.nfds,
              timeout_ms, ret, bsd_errno, was_deferred);

    // Nothing ready and only EventFds (or nothing) to wait on: park the request like Poll does.
    // EventFd changes replay it; a finite timeout also arms the deferral timer.
    if (wait_for_event_fd && IsBsdDeferralEnabled()) {
        const auto now = std::chrono::steady_clock::now();
        if (!deadline || now < *deadline) {
            if (!was_deferred) {
                const auto new_deadline =
                    timeout_ms < 0 ? std::optional<std::chrono::steady_clock::time_point>{}
                                   : std::optional{now + std::chrono::milliseconds(timeout_ms)};
                {
                    std::scoped_lock lock{deferred_poll_mutex};
                    deferred_selects.emplace(
                        &ctx, DeferredSelectState{std::move(requested_sets), new_deadline});
                }
                RegisterBsdDeferredPoll(&ctx, new_deadline);
            }
            ctx.SetIsDeferred();
            return;
        }
    }

    if (was_deferred) {
        {
            std::scoped_lock lock{deferred_poll_mutex};
            deferred_selects.erase(&ctx);
        }
        UnregisterBsdDeferredPoll(&ctx);
    }

    for (size_t i = 0; i < sets.size(); ++i) {
        if (ctx.CanWriteBuffer(i) && ctx.GetWriteBufferSize(i) > 0) {
            sets[i].resize(ctx.GetWriteBufferSize(i));
            ctx.WriteBuffer(sets[i], i);
        }
    }
    respond(ret, bsd_errno);
}

std::pair<int32_t, Errno> BSD::SelectImpl(std::array<std::vector<uint8_t>, 3>& sets, int32_t nfds, int32_t timeout,
                                      bool& wait_for_event_fd) {
    wait_for_event_fd = false;
    if (nfds < 0 || nfds > static_cast<int32_t>(MAX_FD)) {
        return {-1, Errno::INVAL};
    }

    const auto is_set = [&](size_t set, int32_t fd) {
        const size_t byte = static_cast<size_t>(fd) / 8;
        return byte < sets[set].size() && (sets[set][byte] & (1U << (fd % 8))) != 0;
    };

    struct Entry {
        int32_t fd;
        PollEvents requested;
        PollEvents ready;
    };
    std::vector<Entry> entries;
    bool has_event_fd = false;
    bool has_host_socket = false;
    bool event_fd_ready = false;
    for (int32_t fd = 0; fd < nfds; ++fd) {
        PollEvents requested{};
        if (is_set(0, fd)) {
            requested |= PollEvents::In;
        }
        if (is_set(1, fd)) {
            requested |= PollEvents::Out;
        }
        if (is_set(2, fd)) {
            requested |= PollEvents::Pri;
        }
        if (requested == PollEvents{}) {
            continue;
        }
        if (!IsFileDescriptorValid(fd)) {
            return {-1, Errno::BADF};
        }
        Entry entry{fd, requested, PollEvents{}};
        const FileDescriptor& descriptor = *file_descriptors[fd];
        if (descriptor.event_fd) {
            has_event_fd = true;
            entry.ready = descriptor.event_fd->GetPollEvents(requested);
            event_fd_ready |= entry.ready != PollEvents{};
        } else {
            has_host_socket = true;
        }
        entries.push_back(entry);
    }

    if (has_host_socket) {
        // A blocking host poll cannot see EventFd writes, and EventFd deferral cannot see host
        // sockets. Until one wait covers both, refuse the mixed wait instead of missing a wakeup.
        // Like Poll, see PollSetContainsHostSocket.
        if (has_event_fd && !event_fd_ready && timeout != 0) {
            static std::atomic_bool warned{};
            if (!warned.exchange(true)) {
                LOG_WARNING(Service, "Blocking select on sockets and EventFds is not implemented");
            }
            return {-1, Errno::INVAL};
        }

        std::vector<Network::PollFD> host_pollfds;
        std::vector<size_t> host_entries;
        for (size_t i = 0; i < entries.size(); ++i) {
            const FileDescriptor& descriptor = *file_descriptors[entries[i].fd];
            if (descriptor.event_fd) {
                continue;
            }
            Network::PollFD pollfd;
            pollfd.socket = descriptor.socket.get();
            pollfd.events = Translate(entries[i].requested);
            pollfd.revents = Network::PollEvents{};
            host_pollfds.push_back(pollfd);
            host_entries.push_back(i);
        }

        const auto [poll_ret, poll_errno] =
            Network::Poll(host_pollfds, event_fd_ready ? 0 : timeout);
        if (poll_ret < 0) {
            return {-1, Translate(poll_errno)};
        }
        for (size_t k = 0; k < host_pollfds.size(); ++k) {
            entries[host_entries[k]].ready = Translate(host_pollfds[k].revents);
        }
    } else if (!event_fd_ready && timeout != 0) {
        // Only EventFds, or an empty set used as a sleep: the caller defers until a write or
        // the timeout.
        wait_for_event_fd = true;
    }

    for (auto& set : sets) {
        std::fill(set.begin(), set.end(), uint8_t{0});
    }
    const auto mark = [&](size_t set, int32_t fd) {
        const size_t byte = static_cast<size_t>(fd) / 8;
        if (byte < sets[set].size()) {
            sets[set][byte] |= static_cast<uint8_t>(1U << (fd % 8));
        }
    };

    // Like select(), count each ready bit. Errors and hang-ups wake readers and writers.
    int32_t count = 0;
    for (const Entry& entry : entries) {
        const bool error = True(entry.ready & (PollEvents::Err | PollEvents::Hup));
        if (True(entry.requested & PollEvents::In) &&
            (True(entry.ready & PollEvents::In) || error)) {
            mark(0, entry.fd);
            ++count;
        }
        if (True(entry.requested & PollEvents::Out) &&
            (True(entry.ready & PollEvents::Out) || error)) {
            mark(1, entry.fd);
            ++count;
        }
        if (True(entry.requested & PollEvents::Pri) && True(entry.ready & PollEvents::Pri)) {
            mark(2, entry.fd);
            ++count;
        }
    }
    return {count, Errno::SUCCESS};
}

void BSD::Poll(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t nfds = rp.Pop<int32_t>();
    const int32_t timeout = rp.Pop<int32_t>();

    std::vector<uint8_t> read_buffer;
    std::optional<std::chrono::steady_clock::time_point> deadline;
    bool was_deferred = false;
    {
        std::scoped_lock lock{deferred_poll_mutex};
        if (const auto it = deferred_polls.find(&ctx); it != deferred_polls.end()) {
            read_buffer = it->second.read_buffer;
            deadline = it->second.deadline;
            was_deferred = true;
        }
    }

    if (!was_deferred) {
        LOG_DEBUG(Service, "called. nfds={} timeout={}", nfds, timeout);
        const auto live_buffer = ctx.ReadBuffer();
        if (!PollSetContainsEventFd(live_buffer, nfds)) {
            ExecuteWork(ctx, PollWork{
                                 .nfds = nfds,
                                 .timeout = timeout,
                                 .read_buffer = live_buffer,
                                 .write_buffer = std::vector<uint8_t>(ctx.GetWriteBufferSize()),
                             });
            return;
        }

        // Keep the first IPC snapshot while the request is deferred.
        read_buffer.assign(live_buffer.begin(), live_buffer.end());

        // The minimal implementation intentionally handles pure EventFd poll sets only. A mixed
        // host-socket/EventFd wait needs a separate host wakeup bridge and should not be faked by
        // periodic polling.
        if (PollSetContainsHostSocket(read_buffer, nfds)) {
            // A mixed wait needs a host-socket/EventFd wakeup bridge. Returning only the EventFd
            // subset would silently ignore ready sockets, so fail explicitly instead.
            LOG_WARNING(Service, "Mixed socket/EventFd poll is not implemented");
            IPC::ResponseBuilder rb{ctx, 4};
            rb.Push(ResultSuccess);
            rb.Push<int32_t>(-1);
            rb.PushEnum(Errno::INVAL);
            return;
        }
    }

    std::vector<uint8_t> write_buffer(ctx.GetWriteBufferSize());
    auto [ret, bsd_errno] = PollEventFdImpl(write_buffer, read_buffer, nfds);

    if (timeout < -1) {
        ret = -1;
        bsd_errno = Errno::INVAL;
    } else if (ret == 0 && bsd_errno == Errno::SUCCESS && timeout != 0 &&
               IsBsdDeferralEnabled()) {
        const auto now = std::chrono::steady_clock::now();
        if (deadline && now >= *deadline) {
            ret = 0;
        } else {
            if (!was_deferred) {
                const auto new_deadline =
                    timeout < 0
                        ? std::optional<std::chrono::steady_clock::time_point>{}
                        : std::optional{now + std::chrono::milliseconds(timeout)};
                {
                    std::scoped_lock lock{deferred_poll_mutex};
                    deferred_polls.emplace(&ctx, DeferredPollState{read_buffer, new_deadline});
                }
                RegisterBsdDeferredPoll(&ctx, new_deadline);
            }
            ctx.SetIsDeferred();
            return;
        }
    }

    if (was_deferred) {
        {
            std::scoped_lock lock{deferred_poll_mutex};
            deferred_polls.erase(&ctx);
        }
        UnregisterBsdDeferredPoll(&ctx);
    }

    if (!write_buffer.empty()) {
        ctx.WriteBuffer(write_buffer);
    }
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD::Accept(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    ExecuteWork(ctx, AcceptWork{
                         .fd = fd,
                         .write_buffer = std::vector<uint8_t>(ctx.GetWriteBufferSize()),
                     });
}

void BSD::Bind(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={} addrlen={}", fd, ctx.GetReadBufferSize());
    BuildErrnoResponse(ctx, BindImpl(fd, ctx.ReadBuffer()));
}

void BSD::Connect(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={} addrlen={}", fd, ctx.GetReadBufferSize());

    ExecuteWork(ctx, ConnectWork{
                         .fd = fd,
                         .addr = ctx.ReadBuffer(),
                     });
}

void BSD::GetPeerName(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    std::vector<uint8_t> write_buffer(ctx.GetWriteBufferSize());
    const Errno bsd_errno = GetPeerNameImpl(fd, write_buffer);

    ctx.WriteBuffer(write_buffer);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(bsd_errno != Errno::SUCCESS ? -1 : 0);
    rb.PushEnum(bsd_errno);
    rb.Push<uint32_t>(static_cast<uint32_t>(write_buffer.size()));
}

void BSD::GetSockName(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    std::vector<uint8_t> write_buffer(ctx.GetWriteBufferSize());
    const Errno bsd_errno = GetSockNameImpl(fd, write_buffer);

    ctx.WriteBuffer(write_buffer);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(bsd_errno != Errno::SUCCESS ? -1 : 0);
    rb.PushEnum(bsd_errno);
    rb.Push<uint32_t>(static_cast<uint32_t>(write_buffer.size()));
}

void BSD::GetSockOpt(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();
    const uint32_t level = rp.Pop<uint32_t>();
    const OptName optname = static_cast<OptName>(rp.Pop<uint32_t>());

    std::vector<uint8_t> optval(ctx.GetWriteBufferSize());

    LOG_DEBUG(Service, "called. fd={} level={} optname=0x{:x} len=0x{:x}", fd, level, optname,
              optval.size());

    const Errno err = GetSockOptImpl(fd, level, optname, optval);

    ctx.WriteBuffer(optval);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(err == Errno::SUCCESS ? 0 : -1);
    rb.PushEnum(err);
    rb.Push<uint32_t>(static_cast<uint32_t>(optval.size()));
}

void BSD::Listen(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();
    const int32_t backlog = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={} backlog={}", fd, backlog);

    BuildErrnoResponse(ctx, ListenImpl(fd, backlog));
}

void BSD::Fcntl(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();
    const int32_t cmd = rp.Pop<int32_t>();
    const int32_t arg = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={} cmd={} arg={}", fd, cmd, arg);

    const auto [ret, bsd_errno] = FcntlImpl(fd, static_cast<FcntlCmd>(cmd), arg);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<int32_t>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD::SetSockOpt(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const int32_t fd = rp.Pop<int32_t>();
    const uint32_t level = rp.Pop<uint32_t>();
    const OptName optname = static_cast<OptName>(rp.Pop<uint32_t>());
    const auto optval = ctx.ReadBuffer();

    LOG_DEBUG(Service, "called. fd={} level={} optname=0x{:x} optlen={}", fd, level,
              static_cast<uint32_t>(optname), optval.size());

    BuildErrnoResponse(ctx, SetSockOptImpl(fd, level, optname, optval));
}

void BSD::Shutdown(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const int32_t fd = rp.Pop<int32_t>();
    const int32_t how = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={} how={}", fd, how);

    BuildErrnoResponse(ctx, ShutdownImpl(fd, how));
}

void BSD::Recv(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const int32_t fd = rp.Pop<int32_t>();
    const uint32_t flags = rp.Pop<uint32_t>();

    LOG_DEBUG(Service, "called. fd={} flags=0x{:x} len={}", fd, flags, ctx.GetWriteBufferSize());

    ExecuteWork(ctx, RecvWork{
                         .fd = fd,
                         .flags = flags,
                         .message = std::vector<uint8_t>(ctx.GetWriteBufferSize()),
                     });
}

void BSD::RecvFrom(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const int32_t fd = rp.Pop<int32_t>();
    const uint32_t flags = rp.Pop<uint32_t>();

    LOG_DEBUG(Service, "called. fd={} flags=0x{:x} len={} addrlen={}", fd, flags,
              ctx.GetWriteBufferSize(0), ctx.GetWriteBufferSize(1));

    ExecuteWork(ctx, RecvFromWork{
                         .fd = fd,
                         .flags = flags,
                         .message = std::vector<uint8_t>(ctx.GetWriteBufferSize(0)),
                         .addr = std::vector<uint8_t>(ctx.GetWriteBufferSize(1)),
                     });
}

void BSD::Send(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const int32_t fd = rp.Pop<int32_t>();
    const uint32_t flags = rp.Pop<uint32_t>();

    LOG_DEBUG(Service, "called. fd={} flags=0x{:x} len={}", fd, flags, ctx.GetReadBufferSize());

    ExecuteWork(ctx, SendWork{
                         .fd = fd,
                         .flags = flags,
                         .message = ctx.ReadBuffer(),
                     });
}

void BSD::SendTo(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();
    const uint32_t flags = rp.Pop<uint32_t>();

    LOG_DEBUG(Service, "called. fd={} flags=0x{} len={} addrlen={}", fd, flags,
              ctx.GetReadBufferSize(0), ctx.GetReadBufferSize(1));

    ExecuteWork(ctx, SendToWork{
                         .fd = fd,
                         .flags = flags,
                         .message = ctx.ReadBuffer(0),
                         .addr = ctx.ReadBuffer(1),
                     });
}

void BSD::Write(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={} len={}", fd, ctx.GetReadBufferSize());

    if (IsFileDescriptorValid(fd) && file_descriptors[fd]->event_fd) {
        const auto [ret, bsd_errno] = file_descriptors[fd]->event_fd->Write(ctx.ReadBuffer());
        if (bsd_errno == Errno::SUCCESS) {
            SignalBsdDeferral();
        }

        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<int32_t>(ret);
        rb.PushEnum(bsd_errno);
        return;
    }

    ExecuteWork(ctx, SendWork{
                         .fd = fd,
                         .flags = 0,
                         .message = ctx.ReadBuffer(),
                     });
}

void BSD::Read(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    if (!IsFileDescriptorValid(fd)) {
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<int32_t>(-1);
        rb.PushEnum(Errno::BADF);
        return;
    }

    if (file_descriptors[fd]->event_fd) {
        LOG_DEBUG(Service, "called. fd={} len={}", fd, ctx.GetWriteBufferSize());
        std::vector<uint8_t> message(std::min<size_t>(ctx.GetWriteBufferSize(), sizeof(uint64_t)));
        const auto [ret, bsd_errno] = file_descriptors[fd]->event_fd->Read(message);
        if (bsd_errno == Errno::SUCCESS) {
            ctx.WriteBuffer(message);
            SignalBsdDeferral();
        }

        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<int32_t>(ret);
        rb.PushEnum(bsd_errno);
        return;
    }

    LOG_WARNING(Service, "(STUBBED) called. fd={} len={}", fd, ctx.GetWriteBufferSize());

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<uint32_t>(0); // ret
    rb.Push<uint32_t>(0); // bsd errno
}

void BSD::Close(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const int32_t fd = rp.Pop<int32_t>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    BuildErrnoResponse(ctx, CloseImpl(fd));
}

void BSD::DuplicateSocket(HLERequestContext& ctx) {
    struct InputParameters {
        int32_t fd;
        uint64_t reserved;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    struct OutputParameters {
        int32_t ret;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0x8);

    IPC::RequestParser rp{ctx};
    auto input = rp.PopRaw<InputParameters>();

    Expected<int32_t, Errno> res = DuplicateSocketImpl(input.fd);
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .ret = res.value_or(0),
        .bsd_errno = res ? Errno::SUCCESS : res.error(),
    });
}

void BSD::EventFd(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    // Horizon 7.0.0+: EventFd(EventFdFlags flags, uint32_t padding, uint64_t initval).
    const uint32_t flags = rp.Pop<uint32_t>();
    rp.Pop<uint32_t>();
    const uint64_t initval = rp.Pop<uint64_t>();

    constexpr uint32_t EFD_SEMAPHORE = 1U << 0;
    constexpr uint32_t EFD_NONBLOCK = 1U << 2;
    constexpr uint32_t known_flags = EFD_SEMAPHORE | EFD_NONBLOCK;

    LOG_DEBUG(Service, "called. initval={} flags=0x{:x}", initval, flags);
    if (const uint32_t unknown_flags = flags & ~known_flags; unknown_flags != 0) {
        // 0x2 is observed in current Horizon software. It does not affect EventFd counter/poll
        // semantics, so keep it as a no-op instead of rejecting the descriptor.
        LOG_DEBUG(Service, "Ignoring EventFd flags=0x{:x}", unknown_flags);
    }

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);

    if (initval > EventFdEntry::MaxCounter) {
        rb.Push<int32_t>(-1);
        rb.PushEnum(Errno::INVAL);
        return;
    }

    const int32_t fd = AllocateFileDescriptorHandle();
    if (fd < 0) {
        rb.Push<int32_t>(-1);
        rb.PushEnum(Errno::MFILE);
        return;
    }

    file_descriptors[fd] = FileDescriptor{
        .event_fd = std::make_shared<EventFdEntry>(initval, (flags & EFD_SEMAPHORE) != 0,
                                                   (flags & EFD_NONBLOCK) != 0),
        .flags = (flags & EFD_NONBLOCK) != 0 ? static_cast<int32_t>(Network::FLAG_O_NONBLOCK) : 0,
    };

    rb.Push<int32_t>(fd);
    rb.PushEnum(Errno::SUCCESS);
}

template <typename Work>
void BSD::ExecuteWork(HLERequestContext& ctx, Work work) {
    work.Execute(this);
    work.Response(ctx);
}

std::pair<int32_t, Errno> BSD::SocketImpl(Domain domain, Type type, Protocol protocol) {
    if (type == Type::SEQPACKET) {
        UNIMPLEMENTED_MSG("SOCK_SEQPACKET errno management");
    } else if (type == Type::RAW && (domain != Domain::INET || protocol != Protocol::ICMP)) {
        UNIMPLEMENTED_MSG("SOCK_RAW errno management");
    }

    // Horizon accepts SOCK_NONBLOCK and SOCK_CLOEXEC in the type, like FreeBSD.
    constexpr uint32_t SockNonBlock = 0x20000000;
    constexpr uint32_t SockCloExec = 0x10000000;
    const bool nonblocking = (static_cast<uint32_t>(type) & SockNonBlock) != 0;
    type = static_cast<Type>(static_cast<uint32_t>(type) & ~(SockNonBlock | SockCloExec));

    if (domain != Domain::INET && domain != Domain::Unspecified) {
        LOG_WARNING(Service, "Unsupported socket domain={}", domain);
        return {-1, Errno::AFNOSUPPORT};
    }

    const int32_t fd = AllocateFileDescriptorHandle();
    if (fd < 0) {
        LOG_ERROR(Service, "No more file descriptors available");
        return {-1, Errno::MFILE};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    // ENONMEM might be thrown here

    LOG_INFO(Service, "New socket fd={}", fd);

    if (const Errno bsd_errno = MakeSocket(descriptor, domain, type, protocol);
        bsd_errno != Errno::SUCCESS) {
        file_descriptors[fd].reset();
        return {-1, bsd_errno};
    }
    if (nonblocking && descriptor.socket->SetNonBlock(true) == Network::Errno::SUCCESS) {
        descriptor.flags |= static_cast<int32_t>(Network::FLAG_O_NONBLOCK);
    }

    return {fd, Errno::SUCCESS};
}

Errno BSD::MakeSocket(FileDescriptor& descriptor, Domain domain, Type type, Protocol protocol) {
    auto room_member = room_network.GetRoomMember().lock();
    if (room_member && room_member->IsConnected()) {
        descriptor.socket = std::make_shared<Network::ProxySocket>(room_network);
        descriptor.is_room_proxy = true;
    } else {
        descriptor.socket = std::make_shared<Network::Socket>();
    }

    const Network::Errno init_errno =
        descriptor.socket->Initialize(Translate(domain), Translate(type), Translate(protocol));
    if (init_errno != Network::Errno::SUCCESS) {
        return Translate(init_errno);
    }
    descriptor.is_connection_based = IsConnectionBased(type);
    descriptor.setup.domain = domain;
    descriptor.setup.type = type;
    descriptor.setup.protocol = protocol;
    return Errno::SUCCESS;
}

bool BSD::IsBlockedByAirplaneMode(const FileDescriptor& descriptor, const SockAddrIn& addr) {
    // Airplane mode hides the internet, so a guest that kept an IP address from an earlier DNS
    // answer must not reach it either. Loopback stays open, and so do room (LAN) proxy sockets:
    // joining a room is an explicit user choice.
    if (IsInternetAccessEnabled() || addr.ip[0] == 127 || descriptor.is_room_proxy) {
        return false;
    }
    LOG_DEBUG(Service, "Airplane mode: refusing connection to {}.{}.{}.{}", addr.ip[0], addr.ip[1],
              addr.ip[2], addr.ip[3]);
    return true;
}

bool BSD::PollSetContainsEventFd(std::span<const uint8_t> read_buffer, int32_t nfds) const {
    if (nfds <= 0 || read_buffer.size() < static_cast<size_t>(nfds) * sizeof(PollFD)) {
        return false;
    }

    for (int32_t i = 0; i < nfds; ++i) {
        PollFD pollfd{};
        std::memcpy(&pollfd, read_buffer.data() + static_cast<size_t>(i) * sizeof(PollFD),
                    sizeof(PollFD));
        if (pollfd.fd >= 0 && pollfd.fd < static_cast<int32_t>(MAX_FD)) {
            const auto& descriptor = file_descriptors[static_cast<size_t>(pollfd.fd)];
            if (descriptor && descriptor->event_fd) {
                return true;
            }
        }
    }
    return false;
}

bool BSD::PollSetContainsHostSocket(std::span<const uint8_t> read_buffer, int32_t nfds) const {
    if (nfds <= 0 || read_buffer.size() < static_cast<size_t>(nfds) * sizeof(PollFD)) {
        return false;
    }

    for (int32_t i = 0; i < nfds; ++i) {
        PollFD pollfd{};
        std::memcpy(&pollfd, read_buffer.data() + static_cast<size_t>(i) * sizeof(PollFD),
                    sizeof(PollFD));
        if (pollfd.fd >= 0 && pollfd.fd < static_cast<int32_t>(MAX_FD)) {
            const auto& descriptor = file_descriptors[static_cast<size_t>(pollfd.fd)];
            if (descriptor && descriptor->socket) {
                return true;
            }
        }
    }
    return false;
}

std::pair<int32_t, Errno> BSD::PollEventFdImpl(std::vector<uint8_t>& write_buffer,
                                           std::span<const uint8_t> read_buffer, int32_t nfds) {
    if (nfds <= 0) {
        return {-1, Errno::SUCCESS};
    }
    if (read_buffer.size() < static_cast<size_t>(nfds) * sizeof(PollFD) ||
        write_buffer.size() < static_cast<size_t>(nfds) * sizeof(PollFD)) {
        return {-1, Errno::INVAL};
    }

    std::vector<PollFD> fds(static_cast<size_t>(nfds));
    std::memcpy(fds.data(), read_buffer.data(), fds.size() * sizeof(PollFD));

    int32_t ready = 0;
    for (PollFD& pollfd : fds) {
        pollfd.revents = PollEvents{};
        if (pollfd.fd < 0) {
            continue;
        }
        if (pollfd.fd >= static_cast<int32_t>(MAX_FD) || !file_descriptors[pollfd.fd]) {
            pollfd.revents = PollEvents::Nval;
            ++ready;
            continue;
        }

        const auto& descriptor = *file_descriptors[pollfd.fd];
        if (!descriptor.event_fd) {
            continue;
        }

        pollfd.revents = descriptor.event_fd->GetPollEvents(pollfd.events);
        if (pollfd.revents != PollEvents{}) {
            ++ready;
        }
    }

    std::memcpy(write_buffer.data(), fds.data(), fds.size() * sizeof(PollFD));
    return {ready, Errno::SUCCESS};
}

std::pair<int32_t, Errno> BSD::PollImpl(std::vector<uint8_t>& write_buffer, std::span<const uint8_t> read_buffer,
                                    int32_t nfds, int32_t timeout) {
    if (nfds <= 0) {
        // When no entries are provided, -1 is returned with errno zero
        return {-1, Errno::SUCCESS};
    }
    if (read_buffer.size() < nfds * sizeof(PollFD)) {
        return {-1, Errno::INVAL};
    }
    if (write_buffer.size() < nfds * sizeof(PollFD)) {
        return {-1, Errno::INVAL};
    }

    std::vector<PollFD> fds(nfds);
    std::memcpy(fds.data(), read_buffer.data(), nfds * sizeof(PollFD));

    if (timeout >= 0) {
        const int64_t seconds = timeout / 1000;
        const uint64_t nanoseconds = 1'000'000 * (static_cast<uint64_t>(timeout) % 1000);

        if (seconds < 0) {
            return {-1, Errno::INVAL};
        }
        if (nanoseconds > 999'999'999) {
            return {-1, Errno::INVAL};
        }
    } else if (timeout != -1) {
        return {-1, Errno::INVAL};
    }

    for (PollFD& pollfd : fds) {
        ASSERT(False(pollfd.revents));

        if (pollfd.fd >= static_cast<int32_t>(MAX_FD) || pollfd.fd < 0) {
            LOG_ERROR(Service, "File descriptor handle={} is invalid", pollfd.fd);
            pollfd.revents = PollEvents{};
            return {0, Errno::SUCCESS};
        }

        const std::optional<FileDescriptor>& descriptor = file_descriptors[pollfd.fd];
        if (!descriptor) {
            LOG_TRACE(Service, "File descriptor handle={} is not allocated", pollfd.fd);
            pollfd.revents = PollEvents::Nval;
            return {0, Errno::SUCCESS};
        }
    }

    std::vector<Network::PollFD> host_pollfds(fds.size());
    std::transform(fds.begin(), fds.end(), host_pollfds.begin(), [this](PollFD pollfd) {
        Network::PollFD result;
        result.socket = file_descriptors[pollfd.fd]->socket.get();
        result.events = Translate(pollfd.events);
        result.revents = Network::PollEvents{};
        return result;
    });

    const auto result = Network::Poll(host_pollfds, timeout);

    const size_t num = host_pollfds.size();
    for (size_t i = 0; i < num; ++i) {
        fds[i].revents = Translate(host_pollfds[i].revents);
    }
    std::memcpy(write_buffer.data(), fds.data(), nfds * sizeof(PollFD));

    return Translate(result);
}

std::pair<int32_t, Errno> BSD::AcceptImpl(int32_t fd, std::vector<uint8_t>& write_buffer) {
    if (!IsSocketDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    auto [result, bsd_errno] = descriptor.socket->Accept();
    if (bsd_errno != Network::Errno::SUCCESS) {
        return {-1, Translate(bsd_errno)};
    }

    // Accept can block for long: the descriptor is taken only once there is a connection.
    const int32_t new_fd = AllocateFileDescriptorHandle();
    if (new_fd < 0) {
        LOG_ERROR(Service, "No more file descriptors available");
        return {-1, Errno::MFILE};
    }
    FileDescriptor& new_descriptor = *file_descriptors[new_fd];
    new_descriptor.socket = std::move(result.socket);
    new_descriptor.is_connection_based = descriptor.is_connection_based;
    new_descriptor.is_room_proxy = descriptor.is_room_proxy;
    new_descriptor.setup.is_connected = true;

    const SockAddrIn guest_addr_in = Translate(result.sockaddr_in);
    PutValue(write_buffer, guest_addr_in);

    return {new_fd, Errno::SUCCESS};
}

Errno BSD::BindImpl(int32_t fd, std::span<const uint8_t> addr) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }
    ASSERT(addr.size() == sizeof(SockAddrIn));
    auto addr_in = GetValue<SockAddrIn>(addr);

    FileDescriptor& descriptor = *file_descriptors[fd];
    const Errno bsd_errno = Translate(descriptor.socket->Bind(Translate(addr_in)));
    if (bsd_errno == Errno::SUCCESS) {
        descriptor.setup.bound_address = addr_in;
    }
    return bsd_errno;
}

Errno BSD::ConnectImpl(int32_t fd, std::span<const uint8_t> addr) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }

    UNIMPLEMENTED_IF(addr.size() != sizeof(SockAddrIn));
    auto addr_in = GetValue<SockAddrIn>(addr);
    if (IsBlockedByAirplaneMode(*file_descriptors[fd], addr_in)) {
        return Errno::NETUNREACH;
    }

    file_descriptors[fd]->setup.is_connected = true;
    return Translate(file_descriptors[fd]->socket->Connect(Translate(addr_in)));
}

Errno BSD::GetPeerNameImpl(int32_t fd, std::vector<uint8_t>& write_buffer) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }

    const auto [addr_in, bsd_errno] = file_descriptors[fd]->socket->GetPeerName();
    if (bsd_errno != Network::Errno::SUCCESS) {
        return Translate(bsd_errno);
    }
    const SockAddrIn guest_addrin = Translate(addr_in);

    ASSERT(write_buffer.size() >= sizeof(guest_addrin));
    write_buffer.resize(sizeof(guest_addrin));
    PutValue(write_buffer, guest_addrin);
    return Translate(bsd_errno);
}

Errno BSD::GetSockNameImpl(int32_t fd, std::vector<uint8_t>& write_buffer) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }

    const auto [addr_in, bsd_errno] = file_descriptors[fd]->socket->GetSockName();
    if (bsd_errno != Network::Errno::SUCCESS) {
        return Translate(bsd_errno);
    }
    const SockAddrIn guest_addrin = Translate(addr_in);

    ASSERT(write_buffer.size() >= sizeof(guest_addrin));
    write_buffer.resize(sizeof(guest_addrin));
    PutValue(write_buffer, guest_addrin);
    return Translate(bsd_errno);
}

Errno BSD::ListenImpl(int32_t fd, int32_t backlog) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }
    FileDescriptor& descriptor = *file_descriptors[fd];
    const Errno bsd_errno = Translate(descriptor.socket->Listen(backlog));
    if (bsd_errno == Errno::SUCCESS) {
        descriptor.setup.backlog = backlog;
    }
    return bsd_errno;
}

std::pair<int32_t, Errno> BSD::FcntlImpl(int32_t fd, FcntlCmd cmd, int32_t arg) {
    if (!IsFileDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];

    if (descriptor.event_fd) {
        switch (cmd) {
        case FcntlCmd::GETFL:
            ASSERT(arg == 0);
            return {descriptor.event_fd->GetStatusFlags(), Errno::SUCCESS};
        case FcntlCmd::SETFL: {
            const bool enable = (arg & Network::FLAG_O_NONBLOCK) != 0;
            descriptor.event_fd->SetNonBlocking(enable);
            descriptor.flags = arg;
            return {0, Errno::SUCCESS};
        }
        default:
            return {-1, Errno::INVAL};
        }
    }

    switch (cmd) {
    case FcntlCmd::GETFL:
        ASSERT(arg == 0);
        return {descriptor.flags, Errno::SUCCESS};
    case FcntlCmd::SETFL: {
        const bool enable = (arg & Network::FLAG_O_NONBLOCK) != 0;
        const Errno bsd_errno = Translate(descriptor.socket->SetNonBlock(enable));
        if (bsd_errno != Errno::SUCCESS) {
            return {-1, bsd_errno};
        }
        descriptor.flags = arg;
        return {0, Errno::SUCCESS};
    }
    default:
        UNIMPLEMENTED_MSG("Unimplemented cmd={}", cmd);
        return {-1, Errno::SUCCESS};
    }
}

Errno BSD::GetSockOptImpl(int32_t fd, uint32_t level, OptName optname, std::vector<uint8_t>& optval) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }

    if (level != static_cast<uint32_t>(SocketLevel::SOCKET)) {
        UNIMPLEMENTED_MSG("Unknown getsockopt level");
        return Errno::SUCCESS;
    }

    Network::SocketBase* const socket = file_descriptors[fd]->socket.get();

    switch (optname) {
    case OptName::ERROR_: {
        auto [pending_err, getsockopt_err] = socket->GetPendingError();
        if (getsockopt_err == Network::Errno::SUCCESS) {
            Errno translated_pending_err = Translate(pending_err);
            ASSERT_OR_EXECUTE_MSG(
                optval.size() == sizeof(Errno), { return Errno::INVAL; },
                "Incorrect getsockopt option size");
            optval.resize(sizeof(Errno));
            PutValue(optval, translated_pending_err);
        }
        return Translate(getsockopt_err);
    }
    default:
        UNIMPLEMENTED_MSG("Unimplemented optname={}", optname);
        return Errno::SUCCESS;
    }
}

Errno BSD::SetSockOptImpl(int32_t fd, uint32_t level, OptName optname, std::span<const uint8_t> optval) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }

    if (level != static_cast<uint32_t>(SocketLevel::SOCKET)) {
        // TCP-level tuning (keepalive timings, Nagle) does not change the result on the host.
        LOG_DEBUG(Service, "Ignoring setsockopt level={} optname={:#x}", level,
                  static_cast<uint32_t>(optname));
        return Errno::SUCCESS;
    }

    Network::SocketBase* const socket = file_descriptors[fd]->socket.get();
    file_descriptors[fd]->setup.options[optname].assign(optval.begin(), optval.end());

    if (optname == OptName::LINGER) {
        ASSERT(optval.size() == sizeof(Linger));
        auto linger = GetValue<Linger>(optval);
        ASSERT(linger.onoff == 0 || linger.onoff == 1);

        return Translate(socket->SetLinger(linger.onoff != 0, linger.linger));
    }

    if (optname == OptName::SNDTIMEO || optname == OptName::RCVTIMEO) {
        const auto timeout_ms = TimeoutFromGuest(optval);
        if (!timeout_ms) {
            return Errno::INVAL;
        }
        return Translate(optname == OptName::SNDTIMEO ? socket->SetSndTimeo(*timeout_ms)
                                                      : socket->SetRcvTimeo(*timeout_ms));
    }

    if (optval.size() != sizeof(uint32_t)) {
        // Horizon-specific options (for example 0x80000001 with an 8-byte value).
        LOG_DEBUG(Service, "Ignoring setsockopt optname={:#x} size={}", static_cast<uint32_t>(optname),
                  optval.size());
        return Errno::SUCCESS;
    }
    uint32_t value = GetValue<uint32_t>(optval);

    switch (optname) {
    case OptName::REUSEADDR:
        ASSERT(value == 0 || value == 1);
        return Translate(socket->SetReuseAddr(value != 0));
    case OptName::KEEPALIVE:
        ASSERT(value == 0 || value == 1);
        return Translate(socket->SetKeepAlive(value != 0));
    case OptName::BROADCAST:
        ASSERT(value == 0 || value == 1);
        return Translate(socket->SetBroadcast(value != 0));
    case OptName::SNDBUF:
        return Translate(socket->SetSndBuf(value));
    case OptName::RCVBUF:
        return Translate(socket->SetRcvBuf(value));
    case OptName::NOSIGPIPE:
        LOG_WARNING(Service, "(STUBBED) setting NOSIGPIPE to {}", value);
        return Errno::SUCCESS;
    default:
        UNIMPLEMENTED_MSG("Unimplemented optname={}", optname);
        return Errno::SUCCESS;
    }
}

Errno BSD::ShutdownImpl(int32_t fd, int32_t how) {
    if (!IsSocketDescriptorValid(fd)) {
        return Errno::BADF;
    }
    const Network::ShutdownHow host_how = Translate(static_cast<ShutdownHow>(how));
    return Translate(file_descriptors[fd]->socket->Shutdown(host_how));
}

std::pair<int32_t, Errno> BSD::RecvImpl(int32_t fd, uint32_t flags, std::vector<uint8_t>& message) {
    if (!IsSocketDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];

    // Apply flags
    using Network::FLAG_MSG_DONTWAIT;
    using Network::FLAG_O_NONBLOCK;
    if ((flags & FLAG_MSG_DONTWAIT) != 0) {
        flags &= ~FLAG_MSG_DONTWAIT;
        if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
            descriptor.socket->SetNonBlock(true);
        }
    }

    const auto [ret, bsd_errno] = Translate(descriptor.socket->Recv(flags, message));

    // Restore original state
    if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
        descriptor.socket->SetNonBlock(false);
    }

    return {ret, bsd_errno};
}

std::pair<int32_t, Errno> BSD::RecvFromImpl(int32_t fd, uint32_t flags, std::vector<uint8_t>& message,
                                        std::vector<uint8_t>& addr) {
    if (!IsSocketDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];

    Network::SockAddrIn addr_in{};
    Network::SockAddrIn* p_addr_in = nullptr;
    if (descriptor.is_connection_based) {
        // Connection based file descriptors (e.g. TCP) zero addr
        addr.clear();
    } else {
        p_addr_in = &addr_in;
    }

    // Apply flags
    using Network::FLAG_MSG_DONTWAIT;
    using Network::FLAG_O_NONBLOCK;
    if ((flags & FLAG_MSG_DONTWAIT) != 0) {
        flags &= ~FLAG_MSG_DONTWAIT;
        if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
            descriptor.socket->SetNonBlock(true);
        }
    }

    const auto [ret, bsd_errno] = Translate(descriptor.socket->RecvFrom(flags, message, p_addr_in));

    // Restore original state
    if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
        descriptor.socket->SetNonBlock(false);
    }

    if (p_addr_in) {
        if (ret < 0) {
            addr.clear();
        } else {
            ASSERT(addr.size() == sizeof(SockAddrIn));
            const SockAddrIn result = Translate(addr_in);
            PutValue(addr, result);
        }
    }

    return {ret, bsd_errno};
}

std::pair<int32_t, Errno> BSD::SendImpl(int32_t fd, uint32_t flags, std::span<const uint8_t> message) {
    if (!IsSocketDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }
    return Translate(file_descriptors[fd]->socket->Send(message, flags));
}

std::pair<int32_t, Errno> BSD::SendToImpl(int32_t fd, uint32_t flags, std::span<const uint8_t> message,
                                      std::span<const uint8_t> addr) {
    if (!IsSocketDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    Network::SockAddrIn addr_in;
    Network::SockAddrIn* p_addr_in = nullptr;
    if (!addr.empty()) {
        ASSERT(addr.size() == sizeof(SockAddrIn));
        auto guest_addr_in = GetValue<SockAddrIn>(addr);
        if (IsBlockedByAirplaneMode(*file_descriptors[fd], guest_addr_in)) {
            return {-1, Errno::NETUNREACH};
        }
        addr_in = Translate(guest_addr_in);
        p_addr_in = &addr_in;
    }

    return Translate(file_descriptors[fd]->socket->SendTo(flags, message, p_addr_in));
}

Errno BSD::CloseImpl(int32_t fd) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }

    if (file_descriptors[fd]->event_fd) {
        file_descriptors[fd].reset();
        SignalBsdDeferral();
        return Errno::SUCCESS;
    }

    // Keep the socket open while another descriptor or SSL reference still owns it.
    const auto& socket = file_descriptors[fd]->socket;
    const auto descriptor_count = std::count_if(
        file_descriptors.begin(), file_descriptors.end(),
        [&socket](const auto& descriptor) { return descriptor && descriptor->socket == socket; });
    if (descriptor_count == 1) {
        const Errno bsd_errno = Translate(socket->Close());
        if (bsd_errno != Errno::SUCCESS) {
            return bsd_errno;
        }
    }

    LOG_INFO(Service, "Close socket fd={}", fd);

    file_descriptors[fd].reset();
    return Errno::SUCCESS;
}

Expected<int32_t, Errno> BSD::DuplicateSocketImpl(int32_t fd) {
    if (!IsFileDescriptorValid(fd)) {
        return Unexpected(Errno::BADF);
    }

    const int32_t new_fd = AllocateFileDescriptorHandle();
    if (new_fd < 0) {
        LOG_ERROR(Service, "No more file descriptors available");
        return Unexpected(Errno::MFILE);
    }

    file_descriptors[new_fd] = file_descriptors[fd];
    return new_fd;
}

std::optional<std::shared_ptr<Network::SocketBase>> BSD::GetSocket(int32_t fd) {
    if (!IsFileDescriptorValid(fd) || !file_descriptors[fd]->socket) {
        return std::nullopt;
    }
    return file_descriptors[fd]->socket;
}

int32_t BSD::AllocateFileDescriptorHandle() {
    std::scoped_lock lock{file_descriptors_mutex};
    for (int32_t fd = 0; fd < static_cast<int32_t>(file_descriptors.size()); ++fd) {
        if (!file_descriptors[fd]) {
            file_descriptors[fd] = FileDescriptor{};
            return fd;
        }
    }
    return -1;
}

bool BSD::IsFileDescriptorValid(int32_t fd) const noexcept {
    if (fd >= static_cast<int32_t>(MAX_FD) || fd < 0) {
        LOG_ERROR(Service, "Invalid file descriptor handle={}", fd);
        return false;
    }
    if (!file_descriptors[fd]) {
        LOG_ERROR(Service, "File descriptor handle={} is not allocated", fd);
        return false;
    }
    return true;
}

bool BSD::IsSocketDescriptorValid(int32_t fd) const noexcept {
    return IsFileDescriptorValid(fd) && file_descriptors[fd]->socket != nullptr;
}

void BSD::BuildErrnoResponse(HLERequestContext& ctx, Errno bsd_errno) const noexcept {
    IPC::ResponseBuilder rb{ctx, 4};

    rb.Push(ResultSuccess);
    rb.Push<int32_t>(bsd_errno == Errno::SUCCESS ? 0 : -1);
    rb.PushEnum(bsd_errno);
}

void BSD::OnProxyPacketReceived(const Network::ProxyPacket& packet) {
    for (auto& optional_descriptor : file_descriptors) {
        if (!optional_descriptor.has_value()) {
            continue;
        }
        FileDescriptor& descriptor = *optional_descriptor;
        if (descriptor.socket) {
            descriptor.socket->HandleProxyPacket(packet);
        }
    }
}

BSD::BSD(Core::System& system_, const char* name)
    : ServiceFramework{system_, name}, room_network{system_.GetRoomNetwork()} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, &BSD::RegisterClient, "RegisterClient"},
        {1, &BSD::StartMonitoring, "StartMonitoring"},
        {2, &BSD::Socket, "Socket"},
        {3, nullptr, "SocketExempt"},
        {4, nullptr, "Open"},
        {5, &BSD::Select, "Select"},
        {6, &BSD::Poll, "Poll"},
        {7, nullptr, "Sysctl"},
        {8, &BSD::Recv, "Recv"},
        {9, &BSD::RecvFrom, "RecvFrom"},
        {10, &BSD::Send, "Send"},
        {11, &BSD::SendTo, "SendTo"},
        {12, &BSD::Accept, "Accept"},
        {13, &BSD::Bind, "Bind"},
        {14, &BSD::Connect, "Connect"},
        {15, &BSD::GetPeerName, "GetPeerName"},
        {16, &BSD::GetSockName, "GetSockName"},
        {17, &BSD::GetSockOpt, "GetSockOpt"},
        {18, &BSD::Listen, "Listen"},
        {19, nullptr, "Ioctl"},
        {20, &BSD::Fcntl, "Fcntl"},
        {21, &BSD::SetSockOpt, "SetSockOpt"},
        {22, &BSD::Shutdown, "Shutdown"},
        {23, nullptr, "ShutdownAllSockets"},
        {24, &BSD::Write, "Write"},
        {25, &BSD::Read, "Read"},
        {26, &BSD::Close, "Close"},
        {27, &BSD::DuplicateSocket, "DuplicateSocket"},
        {28, nullptr, "GetResourceStatistics"},
        {29, nullptr, "RecvMMsg"},
        {30, nullptr, "SendMMsg"},
        {31, &BSD::EventFd, "EventFd"},
        {32, nullptr, "RegisterResourceStatisticsName"},
        {33, nullptr, "Initialize2"},
    };
    // clang-format on

    RegisterHandlers(functions);

    if (auto room_member = room_network.GetRoomMember().lock()) {
        proxy_packet_received = room_member->BindOnProxyPacketReceived(
            [this](const Network::ProxyPacket& packet) { OnProxyPacketReceived(packet); });
    } else {
        LOG_ERROR(Service, "Network isn't initialized");
    }
}

BSD::~BSD() {
    if (auto room_member = room_network.GetRoomMember().lock()) {
        room_member->Unbind(proxy_packet_received);
    }
}

std::unique_lock<std::mutex> BSD::LockService() {
    // Do not lock socket IClient instances.
    return {};
}

BSDCFG::BSDCFG(Core::System& system_) : ServiceFramework{system_, "bsdcfg"} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, nullptr, "SetIfUp"},
        {1, nullptr, "SetIfUpWithEvent"},
        {2, nullptr, "CancelIf"},
        {3, nullptr, "SetIfDown"},
        {4, nullptr, "GetIfState"},
        {5, nullptr, "DhcpRenew"},
        {6, nullptr, "AddStaticArpEntry"},
        {7, nullptr, "RemoveArpEntry"},
        {8, nullptr, "LookupArpEntry"},
        {9, nullptr, "LookupArpEntry2"},
        {10, nullptr, "ClearArpEntries"},
        {11, nullptr, "ClearArpEntries2"},
        {12, nullptr, "PrintArpEntries"},
        {13, nullptr, "Unknown13"},
        {14, nullptr, "Unknown14"},
        {15, nullptr, "Unknown15"},
    };
    // clang-format on

    RegisterHandlers(functions);
}

BSDCFG::~BSDCFG() = default;

void BSD::SocketSetup::Serialize(Common::StateArchive& ar) {
    ar(domain, type, protocol, options, bound_address, backlog);
}

void BSD::Serialize(SaveState::Archive& ar) {
    for (int32_t fd = 0; fd < static_cast<int32_t>(MAX_FD); ++fd) {
        std::optional<FileDescriptor>& file = file_descriptors[fd];
        bool is_open = file.has_value();
        bool is_event = is_open && file->event_fd != nullptr;
        ar(is_open, is_event);
        if (ar.IsLoading()) {
            file.reset();
        }
        if (!is_open) {
            continue;
        }
        if (!is_event) {
            SerializeSocket(ar, fd);
            continue;
        }
        if (ar.IsLoading()) {
            file.emplace(FileDescriptor{.event_fd = std::make_shared<EventFdEntry>(0, false, false)});
        }
        ar(file->flags, *file->event_fd);
    }
}

// Some games open a socket and never use it: it is made again. Another machine is not in the state.
void BSD::SerializeSocket(SaveState::Archive& ar, int32_t fd) {
    std::optional<FileDescriptor>& file = file_descriptors[fd];
    if (ar.IsSaving() &&
        (file->setup.is_connected || file->is_room_proxy || file->socket.use_count() > 1)) {
        ar.Refuse("The game is connected to the network");
    }
    SocketSetup setup;
    int32_t flags = 0;
    if (ar.IsSaving()) {
        setup = file->setup;
        flags = file->flags;
    }
    ar(setup, flags);
    if (!ar.IsLoading()) {
        return;
    }
    file = FileDescriptor{};
    if (const Errno bsd_errno = MakeSocket(*file, setup.domain, setup.type, setup.protocol);
        bsd_errno != Errno::SUCCESS) {
        LOG_WARNING(Service, "Socket fd={} cannot be made again: {}", fd, bsd_errno);
    }
    for (const auto& [name, value] : setup.options) {
        SetSockOptImpl(fd, static_cast<uint32_t>(SocketLevel::SOCKET), name, value);
    }
    if (setup.bound_address) {
        const std::span<const uint8_t> address{reinterpret_cast<const uint8_t*>(&*setup.bound_address),
                                               sizeof(SockAddrIn)};
        if (const Errno bsd_errno = BindImpl(fd, address); bsd_errno != Errno::SUCCESS) {
            LOG_WARNING(Service, "Socket fd={} cannot be bound again: {}", fd, bsd_errno);
        }
    }
    if (setup.backlog) {
        ListenImpl(fd, *setup.backlog);
    }
    FcntlImpl(fd, FcntlCmd::SETFL, flags);
}

void BSD::ForgetRequest(const HLERequestContext& ctx) {
    UnregisterBsdDeferredPoll(&ctx);
    std::scoped_lock lock{deferred_poll_mutex};
    deferred_polls.erase(&ctx);
    deferred_selects.erase(&ctx);
}

} // namespace Service::Sockets
