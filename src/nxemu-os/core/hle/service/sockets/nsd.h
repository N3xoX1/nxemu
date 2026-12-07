// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "core/hle/service/service.h"

namespace Core {
class System;
}

namespace Service::Sockets {

/// Applies the NSD substitutions to a host name: '%' becomes the environment ("lp1").
std::string ResolveNsdFqdn(const std::string& fqdn);

class NSD final : public ServiceFramework<NSD> {
public:
    explicit NSD(Core::System& system_, const char* name);
    ~NSD() override;

private:
    void SetChangeEnvironmentIdentifierDisabled(HLERequestContext& ctx);
    void Resolve(HLERequestContext& ctx);
    void ResolveEx(HLERequestContext& ctx);
    void GetEnvironmentIdentifier(HLERequestContext& ctx);
    void GetApplicationServerEnvironmentType(HLERequestContext& ctx);
};

} // namespace Service::Sockets
