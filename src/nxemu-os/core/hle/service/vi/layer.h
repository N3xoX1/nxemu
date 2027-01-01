// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#include "common/state_archive.h"

namespace Service::VI {

class Display;

class Layer {
public:
    constexpr Layer() = default;

    void Initialize(uint64_t id, uint64_t owner_aruid, Display* display, int32_t consumer_binder_id,
                    int32_t producer_binder_id) {
        m_id = id;
        m_owner_aruid = owner_aruid;
        m_display = display;
        m_consumer_binder_id = consumer_binder_id;
        m_producer_binder_id = producer_binder_id;
        m_is_initialized = true;
    }

    void Finalize() {
        m_id = {};
        m_owner_aruid = {};
        m_display = {};
        m_consumer_binder_id = {};
        m_producer_binder_id = {};
        m_is_initialized = {};
    }

    void Open() {
        m_is_open = true;
    }

    void Close() {
        m_is_open = false;
    }

    uint64_t GetId() const {
        return m_id;
    }

    uint64_t GetOwnerAruid() const {
        return m_owner_aruid;
    }

    Display* GetDisplay() const {
        return m_display;
    }

    int32_t GetConsumerBinderId() const {
        return m_consumer_binder_id;
    }

    int32_t GetProducerBinderId() const {
        return m_producer_binder_id;
    }

    bool IsInitialized() const {
        return m_is_initialized;
    }

    bool IsOpen() const {
        return m_is_open;
    }

    // The display is given again by the container.
    void Serialize(Common::StateArchive& ar) {
        ar(m_id, m_owner_aruid, m_consumer_binder_id, m_producer_binder_id, m_is_initialized,
           m_is_open);
    }
    void SetDisplay(Display* display) {
        m_display = display;
    }

private:
    uint64_t m_id{};
    uint64_t m_owner_aruid{};
    Display* m_display{};
    int32_t m_consumer_binder_id{};
    int32_t m_producer_binder_id{};
    bool m_is_initialized{};
    bool m_is_open{};
};

} // namespace Service::VI
