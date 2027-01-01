// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace Kernel
{
class KAutoObject;
}

namespace Service
{
class HLERequestContext;
class ServerManager;
class SessionRequestHandler;
} // namespace Service

// Objects that a service returned to the game are not saved member by member: a state holds the request
// that returned them, and a load sends it again. So a service gives a new object no work to do, and the
// object is made by the code that makes it in a normal run.
namespace SaveState
{

struct Request;

// The object is the output with this number of the request.
struct Origin
{
    std::shared_ptr<const Request> request;
    uint32_t output = 0;

    explicit operator bool() const
    {
        return request != nullptr;
    }
};

// A kernel object that may be gone, or whose memory may hold another object by now
class WeakObject
{
public:
    WeakObject() = default;
    explicit WeakObject(Kernel::KAutoObject * object);

    // Only the caller can know which objects are alive.
    bool Is(const Kernel::KAutoObject * object) const;

    Kernel::KAutoObject * Address() const
    {
        return m_object;
    }

private:
    Kernel::KAutoObject * m_object = nullptr;
    uint64_t m_serial = 0;
};

struct Request
{
    static constexpr std::size_t CommandWords = 0x100 / sizeof(uint32_t);

    // The object that got the request. A connection to a named service has none.
    Origin target;
    std::string service;

    std::array<uint32_t, CommandWords> command{};
    bool is_domain = false;
    std::vector<std::vector<uint8_t>> buffers_a;
    std::vector<std::vector<uint8_t>> buffers_x;
    std::vector<WeakObject> objects;

    const std::string & ServiceName() const;
};

// What a request that is sent again gets instead of the memory and the handles of a game thread, and
// where it puts the objects it returns.
struct Replay
{
    std::shared_ptr<const Request> request;
    std::vector<Kernel::KAutoObject *> objects;
    uint64_t process_id = 0;

    std::vector<std::shared_ptr<Service::SessionRequestHandler>> handlers;
};

// Remembers where the handlers that the game got from services come from.
class OriginLog
{
public:
    using HandlerFactory = std::function<std::shared_ptr<Service::SessionRequestHandler>()>;

    struct Server
    {
        Service::ServerManager * manager;
        HandlerFactory connect;
    };

    void AddServer(const std::string & service, Server server);
    void RemoveServers(const Service::ServerManager * manager);
    // Null when no server has this name
    const Server * FindServer(const std::string & service) const;
    std::set<Service::ServerManager *> Servers() const;

    // A handler that a server made for a new connection
    static void SetConnected(Service::SessionRequestHandler & handler, const std::string & service);

    // Called when a request returns an object. The first origin of an object stays.
    static void Returned(Service::HLERequestContext & context, Service::SessionRequestHandler & handler);

private:
    mutable std::mutex m_mutex;
    std::map<std::string, Server> m_servers;
};

} // namespace SaveState
