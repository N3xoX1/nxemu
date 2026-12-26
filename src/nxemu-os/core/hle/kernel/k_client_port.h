// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include <cstdint>
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/result.h"

namespace Kernel {

class KLightClientSession;
class KClientSession;
class KernelCore;
class KPort;

class KClientPort final : public KSynchronizationObject {
    KERNEL_AUTOOBJECT_TRAITS(KClientPort, KSynchronizationObject);

public:
    explicit KClientPort(KernelCore& kernel);
    ~KClientPort() override;

    void Initialize(KPort* parent, int32_t max_sessions);
    void OnSessionFinalized();
    void OnServerClosed();

    const KPort* GetParent() const {
        return m_parent;
    }
    KPort* GetParent() {
        return m_parent;
    }

    int32_t GetNumSessions() const {
        return m_num_sessions;
    }
    int32_t GetPeakSessions() const {
        return m_peak_sessions;
    }
    int32_t GetMaxSessions() const {
        return m_max_sessions;
    }

    bool IsLight() const;
    bool IsServerClosed() const;

    // Overridden virtual functions.
    void Destroy() override;
    bool IsSignaled() const override;

    Result CreateSession(KClientSession** out);
    Result CreateLightSession(KLightClientSession** out);

private:
    std::atomic<int32_t> m_num_sessions{};
    std::atomic<int32_t> m_peak_sessions{};
    int32_t m_max_sessions{};
    KPort* m_parent{};
};

} // namespace Kernel
