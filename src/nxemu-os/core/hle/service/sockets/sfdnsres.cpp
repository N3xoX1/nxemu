// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "common/std_string.h"
#include "module_common/log.h"
#include "common/swap.h"
#include <cstdint>
#include "core/core.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/sockets/nsd.h"
#include "core/hle/service/sockets/sfdnsres.h"
#include "core/hle/service/sockets/sockets.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"
#include "core/memory.h"

namespace Service::Sockets {

SFDNSRES::SFDNSRES(Core::System& system_) : ServiceFramework{system_, "sfdnsres"} {
    static const FunctionInfo functions[] = {
        {0, nullptr, "SetDnsAddressesPrivateRequest"},
        {1, nullptr, "GetDnsAddressPrivateRequest"},
        {2, &SFDNSRES::GetHostByNameRequest, "GetHostByNameRequest"},
        {3, nullptr, "GetHostByAddrRequest"},
        {4, nullptr, "GetHostStringErrorRequest"},
        {5, &SFDNSRES::GetGaiStringErrorRequest, "GetGaiStringErrorRequest"},
        {6, &SFDNSRES::GetAddrInfoRequest, "GetAddrInfoRequest"},
        {7, &SFDNSRES::GetNameInfoRequest, "GetNameInfoRequest"},
        {8, nullptr, "RequestCancelHandleRequest"},
        {9, nullptr, "CancelRequest"},
        {10, &SFDNSRES::GetHostByNameRequestWithOptions, "GetHostByNameRequestWithOptions"},
        {11, nullptr, "GetHostByAddrRequestWithOptions"},
        {12, &SFDNSRES::GetAddrInfoRequestWithOptions, "GetAddrInfoRequestWithOptions"},
        {13, &SFDNSRES::GetNameInfoRequest, "GetNameInfoRequestWithOptions"},
        {14, &SFDNSRES::ResolverSetOptionRequest, "ResolverSetOptionRequest"},
        {15, nullptr, "ResolverGetOptionRequest"},
    };
    RegisterHandlers(functions);
}

SFDNSRES::~SFDNSRES() = default;

enum class NetDbError : int32_t {
    Internal = -1,
    Success = 0,
    HostNotFound = 1,
    TryAgain = 2,
    NoRecovery = 3,
    NoData = 4,
};

static NetDbError GetAddrInfoErrorToNetDbError(GetAddrInfoError result) {
    // These combinations have been verified on console (but are not
    // exhaustive).
    switch (result) {
    case GetAddrInfoError::SUCCESS:
        return NetDbError::Success;
    case GetAddrInfoError::AGAIN:
        return NetDbError::TryAgain;
    case GetAddrInfoError::NODATA:
        return NetDbError::HostNotFound;
    case GetAddrInfoError::SERVICE:
        return NetDbError::Success;
    default:
        return NetDbError::HostNotFound;
    }
}

static Errno GetAddrInfoErrorToErrno(GetAddrInfoError result) {
    // These combinations have been verified on console (but are not
    // exhaustive).
    switch (result) {
    case GetAddrInfoError::SUCCESS:
        // Note: Sometimes a successful lookup sets errno to EADDRNOTAVAIL for
        // some reason, but that doesn't seem useful to implement.
        return Errno::SUCCESS;
    case GetAddrInfoError::AGAIN:
        return Errno::SUCCESS;
    case GetAddrInfoError::NODATA:
        return Errno::SUCCESS;
    case GetAddrInfoError::SERVICE:
        return Errno::INVAL;
    default:
        return Errno::SUCCESS;
    }
}

template <typename T>
static void Append(std::vector<uint8_t>& vec, T t) {
    const size_t offset = vec.size();
    vec.resize(offset + sizeof(T));
    std::memcpy(vec.data() + offset, &t, sizeof(T));
}

static void AppendNulTerminated(std::vector<uint8_t>& vec, std::string_view str) {
    const size_t offset = vec.size();
    vec.resize(offset + str.size() + 1);
    std::memmove(vec.data() + offset, str.data(), str.size());
}

// We implement gethostbyname using the host's getaddrinfo rather than the
// host's gethostbyname, because it simplifies portability: e.g., getaddrinfo
// behaves the same on Unix and Windows, unlike gethostbyname where Windows
// doesn't implement h_errno.
static std::vector<uint8_t> SerializeAddrInfoAsHostEnt(const std::vector<Network::AddrInfo>& vec,
                                                  std::string_view host) {

    std::vector<uint8_t> data;
    // h_name: use the input hostname (append nul-terminated)
    AppendNulTerminated(data, host);
    // h_aliases: leave empty

    Append<u32_be>(data, 0); // count of h_aliases
    // (If the count were nonzero, the aliases would be appended as nul-terminated here.)
    Append<u16_be>(data, static_cast<uint16_t>(Domain::INET)); // h_addrtype
    Append<u16_be>(data, sizeof(Network::IPv4Address));   // h_length
    // h_addr_list:
    size_t count = vec.size();
    ASSERT(count <= UINT32_MAX);
    Append<u32_be>(data, static_cast<uint32_t>(count));
    for (const Network::AddrInfo& addrinfo : vec) {
        // On the Switch, this is passed through htonl despite already being
        // big-endian, so it ends up as little-endian.
        Append<u32_le>(data, Network::IPv4AddressToInteger(addrinfo.addr.ip));

        LOG_INFO(Service, "Resolved host '{}' to IPv4 address {}", host,
                 Network::IPv4AddressToString(addrinfo.addr.ip));
    }
    return data;
}

static std::pair<uint32_t, GetAddrInfoError> GetHostByNameRequestImpl(HLERequestContext& ctx) {
    struct InputParameters {
        uint8_t use_nsd_resolve;
        uint32_t cancel_handle;
        uint64_t process_id;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    IPC::RequestParser rp{ctx};
    const auto parameters = rp.PopRaw<InputParameters>();

    LOG_WARNING(
        Service,
        "called, use_nsd_resolve={}, ignored: cancel_handle={}, process_id={}",
        parameters.use_nsd_resolve, parameters.cancel_handle, parameters.process_id);

    const auto host_buffer = ctx.ReadBuffer(0);
    std::string host = stdstr().FromNulTerminated(host_buffer);
    if (parameters.use_nsd_resolve) {
        host = ResolveNsdFqdn(host);
    }
    // For now, ignore options, which are in input buffer 1 for GetHostByNameRequestWithOptions.

    if (!IsInternetAccessEnabled() && host != "localhost") {
        LOG_DEBUG(Network, "Guest Internet access is disabled, refusing DNS lookup for {}", host);
        return {0, GetAddrInfoError::NODATA};
    }

    // Prevent resolution of Nintendo servers
    if (host.find("srv.nintendo.net") != std::string::npos) {
        LOG_WARNING(Network, "Resolution of hostname {} requested, returning EAI_AGAIN", host);
        return {0, GetAddrInfoError::AGAIN};
    }

    auto res = Network::GetAddressInfo(host, /*service*/ std::nullopt);
    if (!res.has_value()) {
        return {0, Translate(res.error())};
    }

    const std::vector<uint8_t> data = SerializeAddrInfoAsHostEnt(res.value(), host);
    const uint32_t data_size = static_cast<uint32_t>(data.size());
    ctx.WriteBuffer(data, 0);

    return {data_size, GetAddrInfoError::SUCCESS};
}

void SFDNSRES::GetHostByNameRequest(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] = GetHostByNameRequestImpl(ctx);

    struct OutputParameters {
        NetDbError netdb_error;
        Errno bsd_errno;
        uint32_t data_size;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
        .data_size = data_size,
    });
}

void SFDNSRES::GetHostByNameRequestWithOptions(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] = GetHostByNameRequestImpl(ctx);

    struct OutputParameters {
        uint32_t data_size;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .data_size = data_size,
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
    });
}

static std::vector<uint8_t> SerializeAddrInfo(const std::vector<Network::AddrInfo>& vec,
                                         std::string_view host) {
    // Adapted from
    // https://github.com/switchbrew/libnx/blob/c5a9a909a91657a9818a3b7e18c9b91ff0cbb6e3/nx/source/runtime/resolver.c#L190
    std::vector<uint8_t> data;

    for (const Network::AddrInfo& addrinfo : vec) {
        // serialized addrinfo:
        Append<u32_be>(data, 0xBEEFCAFE);                                        // magic
        Append<u32_be>(data, 0);                                                 // ai_flags
        Append<u32_be>(data, static_cast<uint32_t>(Translate(addrinfo.family)));      // ai_family
        Append<u32_be>(data, static_cast<uint32_t>(Translate(addrinfo.socket_type))); // ai_socktype
        Append<u32_be>(data, static_cast<uint32_t>(Translate(addrinfo.protocol)));    // ai_protocol
        Append<u32_be>(data, sizeof(SockAddrIn));                                // ai_addrlen
        // ^ *not* sizeof(SerializedSockAddrIn), not that it matters since they're the same size

        // ai_addr:
        Append<u16_be>(data, static_cast<uint16_t>(Translate(addrinfo.addr.family))); // sin_family
        // On the Switch, the following fields are passed through htonl despite
        // already being big-endian, so they end up as little-endian.
        Append<u16_le>(data, addrinfo.addr.portno);                            // sin_port
        Append<u32_le>(data, Network::IPv4AddressToInteger(addrinfo.addr.ip)); // sin_addr
        data.resize(data.size() + 8, 0);                                       // sin_zero

        if (addrinfo.canon_name.has_value()) {
            AppendNulTerminated(data, *addrinfo.canon_name);
        } else {
            data.push_back(0);
        }

        LOG_INFO(Service, "Resolved host '{}' to IPv4 address {}", host,
                 Network::IPv4AddressToString(addrinfo.addr.ip));
    }

    data.resize(data.size() + 4, 0); // 4-byte sentinel value

    return data;
}

// The hints come serialized like the results: a magic, then ai_flags. The rest is ignored for now.
static bool HasPassiveHint(std::span<const uint8_t> buffer) {
    constexpr uint32_t AiPassive = 1;
    std::array<u32_be, 2> hints{};
    if (buffer.size() < sizeof(hints)) {
        return false;
    }
    std::memcpy(hints.data(), buffer.data(), sizeof(hints));
    return hints[0] == 0xBEEFCAFE && (hints[1] & AiPassive) != 0;
}

static std::pair<uint32_t, GetAddrInfoError> GetAddrInfoRequestImpl(HLERequestContext& ctx) {
    struct InputParameters {
        uint8_t use_nsd_resolve;
        uint32_t cancel_handle;
        uint64_t process_id;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    IPC::RequestParser rp{ctx};
    const auto parameters = rp.PopRaw<InputParameters>();

    LOG_WARNING(
        Service,
        "called, use_nsd_resolve={}, ignored: cancel_handle={}, process_id={}",
        parameters.use_nsd_resolve, parameters.cancel_handle, parameters.process_id);

    // A game that wants a local address sends a service and no host. ReadBuffer would then take the
    // options of GetAddrInfoRequestWithOptions, which can be in the first X buffer, for the host.
    std::string host;
    if (!ctx.BufferDescriptorA().empty() && ctx.BufferDescriptorA()[0].Size() != 0) {
        host = stdstr().FromNulTerminated(ctx.ReadBufferA(0));
    }
    if (parameters.use_nsd_resolve && !host.empty()) {
        host = ResolveNsdFqdn(host);
    }

    std::optional<std::string> service = std::nullopt;
    if (ctx.CanReadBuffer(1)) {
        const std::span<const uint8_t> service_buffer = ctx.ReadBuffer(1);
        service = stdstr().FromNulTerminated(service_buffer);
    }

    const bool is_local = host == "localhost" || (host.empty() && service.has_value());
    if (!IsInternetAccessEnabled() && !is_local) {
        LOG_DEBUG(Network, "Guest Internet access is disabled, refusing DNS lookup for {}", host);
        return {0, GetAddrInfoError::NODATA};
    }

    // Prevent resolution of Nintendo servers
    if (host.find("srv.nintendo.net") != std::string::npos) {
        LOG_WARNING(Network, "Resolution of hostname {} requested, returning EAI_AGAIN", host);
        return {0, GetAddrInfoError::AGAIN};
    }

    const bool passive = ctx.CanReadBuffer(2) && HasPassiveHint(ctx.ReadBuffer(2));
    const Common::Expected<std::vector<Network::AddrInfo>, Network::GetAddrInfoError> res =
        Network::GetAddressInfo(host, service, passive);
    if (!res.has_value()) {
        return {0, Translate(res.error())};
    }

    const std::vector<uint8_t> data = SerializeAddrInfo(res.value(), host);
    const uint32_t data_size = static_cast<uint32_t>(data.size());
    ctx.WriteBuffer(data, 0);

    return {data_size, GetAddrInfoError::SUCCESS};
}

void SFDNSRES::GetAddrInfoRequest(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] = GetAddrInfoRequestImpl(ctx);

    struct OutputParameters {
        Errno bsd_errno;
        GetAddrInfoError gai_error;
        uint32_t data_size;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
        .gai_error = emu_gai_err,
        .data_size = data_size,
    });
}

void SFDNSRES::GetGaiStringErrorRequest(HLERequestContext& ctx) {
    struct InputParameters {
        GetAddrInfoError gai_errno;
    };
    IPC::RequestParser rp{ctx};
    auto input = rp.PopRaw<InputParameters>();

    const std::string result = Translate(input.gai_errno);
    ctx.WriteBuffer(result);

    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void SFDNSRES::GetAddrInfoRequestWithOptions(HLERequestContext& ctx) {
    // Additional options are ignored
    auto [data_size, emu_gai_err] = GetAddrInfoRequestImpl(ctx);

    struct OutputParameters {
        uint32_t data_size;
        GetAddrInfoError gai_error;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0x10);

    IPC::ResponseBuilder rb{ctx, 6};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .data_size = data_size,
        .gai_error = emu_gai_err,
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
    });
}

void SFDNSRES::GetNameInfoRequest(HLERequestContext& ctx) {
    struct InputParameters {
        uint32_t flags;
        uint32_t cancel_handle;
        uint64_t pid_placeholder;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    constexpr uint32_t NiNameRequired = 0x04;

    IPC::RequestParser rp{ctx};
    const auto parameters = rp.PopRaw<InputParameters>();

    LOG_DEBUG(Service,
              "GetNameInfoRequest: flags={:#x}, cancel_handle={}, pid_placeholder={}",
              parameters.flags, parameters.cancel_handle, parameters.pid_placeholder);

    GetAddrInfoError gai_error = GetAddrInfoError::SUCCESS;
    std::string host;
    std::string service;

    const bool wants_host = ctx.CanWriteBuffer(0) && ctx.GetWriteBufferSize(0) != 0;
    const bool wants_service = ctx.CanWriteBuffer(1) && ctx.GetWriteBufferSize(1) != 0;

    // Commands 7 and 13 share this fallback; it does not use resolver options.
    const auto input_buffer = ctx.ReadBuffer(0);
    if (input_buffer.size() < sizeof(SockAddrIn)) {
        LOG_WARNING(Service, "GetNameInfoRequest: sockaddr buffer is too small ({})",
                    input_buffer.size());
        gai_error = GetAddrInfoError::FAMILY;
    } else {
        SockAddrIn guest_address{};
        std::memcpy(&guest_address, input_buffer.data(), sizeof(guest_address));

        if (guest_address.family != static_cast<uint8_t>(Domain::INET)) {
            LOG_WARNING(Service, "GetNameInfoRequest: unsupported address family={}",
                        guest_address.family);
            gai_error = GetAddrInfoError::FAMILY;
        } else if (wants_host && (parameters.flags & NiNameRequired) != 0) {
            // Reverse DNS is unsupported, so NI_NAMEREQD returns NONAME.
            gai_error = GetAddrInfoError::NONAME;
        } else {
            host = Network::IPv4AddressToString(guest_address.ip);
            const uint16_t port = static_cast<uint16_t>((guest_address.portno >> 8) |
                                              (guest_address.portno << 8));
            service = std::to_string(port);

            // HOS reports EAI_MEMORY when either IPv4 output buffer is too small.
            if ((wants_host && ctx.GetWriteBufferSize(0) < host.size() + 1) ||
                (wants_service && ctx.GetWriteBufferSize(1) < service.size() + 1)) {
                gai_error = GetAddrInfoError::MEMORY;
            }
        }
    }

    if (gai_error == GetAddrInfoError::SUCCESS) {
        if (wants_host) {
            host.push_back('\0');
            ctx.WriteBuffer(host, 0);
        }
        if (wants_service) {
            service.push_back('\0');
            ctx.WriteBuffer(service, 1);
        }
    }

    struct OutputParameters {
        Errno bsd_errno;
        GetAddrInfoError gai_error;
    };
    static_assert(sizeof(OutputParameters) == 0x8);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .bsd_errno = GetAddrInfoErrorToErrno(gai_error),
        .gai_error = gai_error,
    });
}

void SFDNSRES::ResolverSetOptionRequest(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 3};

    rb.Push(ResultSuccess);
    rb.Push<int32_t>(0); // bsd errno
}

} // namespace Service::Sockets
