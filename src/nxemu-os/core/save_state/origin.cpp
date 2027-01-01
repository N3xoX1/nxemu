// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/origin.h"

#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/service/hle_ipc.h"

namespace SaveState
{

WeakObject::WeakObject(Kernel::KAutoObject * object) :
    m_object(object),
    m_serial(object ? object->GetSerial() : 0)
{
}

bool WeakObject::Is(const Kernel::KAutoObject * object) const
{
    return object && object == m_object && m_object->GetSerial() == m_serial;
}

const std::string & Request::ServiceName() const
{
    const Request * root = this;
    while (root->target)
    {
        root = root->target.request.get();
    }
    return root->service;
}

void OriginLog::AddServer(const std::string & service, Server server)
{
    std::scoped_lock lock{m_mutex};
    m_servers.insert_or_assign(service, std::move(server));
}

void OriginLog::RemoveServers(const Service::ServerManager * manager)
{
    std::scoped_lock lock{m_mutex};
    std::erase_if(m_servers, [&](const auto & entry) { return entry.second.manager == manager; });
}

const OriginLog::Server * OriginLog::FindServer(const std::string & service) const
{
    std::scoped_lock lock{m_mutex};
    const std::map<std::string, Server>::const_iterator server = m_servers.find(service);
    return server == m_servers.end() ? nullptr : &server->second;
}

std::set<Service::ServerManager *> OriginLog::Servers() const
{
    std::scoped_lock lock{m_mutex};
    std::set<Service::ServerManager *> servers;
    for (const auto & [service, server] : m_servers)
    {
        servers.insert(server.manager);
    }
    return servers;
}

void OriginLog::SetConnected(Service::SessionRequestHandler & handler, const std::string & service)
{
    if (handler.GetOrigin())
    {
        return;
    }
    const std::shared_ptr<Request> request = std::make_shared<Request>();
    request->service = service;
    handler.SetOrigin({request, 0});
}

void OriginLog::Returned(Service::HLERequestContext & context, Service::SessionRequestHandler & handler)
{
    const uint32_t output = context.NextHandlerOutput();
    if (!handler.GetOrigin())
    {
        handler.SetOrigin({context.GetOriginRequest(), output});
    }
}

} // namespace SaveState
