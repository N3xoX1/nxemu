// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include "core/hle/service/vi/layer.h"

namespace Service::VI {

class LayerList {
public:
    constexpr LayerList() = default;

    Layer* CreateLayer(uint64_t owner_aruid, Display* display, int32_t consumer_binder_id,
                       int32_t producer_binder_id) {
        Layer* const layer = GetFreeLayer();
        if (!layer) {
            return nullptr;
        }

        layer->Initialize(++m_next_id, owner_aruid, display, consumer_binder_id,
                          producer_binder_id);
        return layer;
    }

    bool DestroyLayer(uint64_t layer_id) {
        Layer* const layer = GetLayerById(layer_id);
        if (!layer) {
            return false;
        }

        layer->Finalize();
        return true;
    }

    Layer* GetLayerById(uint64_t layer_id) {
        for (auto& layer : m_layers) {
            if (layer.IsInitialized() && layer.GetId() == layer_id) {
                return &layer;
            }
        }

        return nullptr;
    }

    template <typename F>
    void ForEachLayer(F&& cb) {
        for (auto& layer : m_layers) {
            if (layer.IsInitialized()) {
                cb(layer);
            }
        }
    }

    void Serialize(Common::StateArchive& ar) {
        ar(m_layers, m_next_id);
    }

private:
    Layer* GetFreeLayer() {
        for (auto& layer : m_layers) {
            if (!layer.IsInitialized()) {
                return &layer;
            }
        }

        return nullptr;
    }

private:
    std::array<Layer, 8> m_layers{};
    uint64_t m_next_id{};
};

} // namespace Service::VI
