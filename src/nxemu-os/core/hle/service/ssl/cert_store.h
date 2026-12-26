// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <span>
#include <vector>

#include "core/hle/result.h"
#include "core/hle/service/ssl/ssl_types.h"

namespace Core {
class System;
}

namespace Service::SSL {

class CertStore {
public:
    explicit CertStore(Core::System& system);
    ~CertStore();

    /// interface_version is the value the client passed to SetInterfaceVersion (0 if never set).
    Result GetCertificates(uint32_t* out_num_entries, std::span<uint8_t> out_data,
                           std::span<const CaCertificateId> certificate_ids,
                           uint32_t interface_version);
    Result GetCertificateBufSize(uint32_t* out_size, uint32_t* out_num_entries,
                                 std::span<const CaCertificateId> certificate_ids,
                                 uint32_t interface_version);

private:
    template <typename F>
    void ForEachCertificate(std::span<const CaCertificateId> certs, uint32_t interface_version,
                            F&& f);

private:
    struct Certificate {
        TrustedCertStatus status;
        std::vector<uint8_t> der_data;
    };

    std::map<CaCertificateId, Certificate> m_certs;
};

} // namespace Service::SSL
