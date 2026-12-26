// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/nvnflinger/buffer_item_consumer.h"
#include "core/hle/service/nvnflinger/hwc_layer.h"

namespace Service::Nvnflinger {

struct Layer {
    explicit Layer(std::shared_ptr<android::BufferItemConsumer> buffer_item_consumer_,
                   int32_t consumer_id_)
        : buffer_item_consumer(std::move(buffer_item_consumer_)), consumer_id(consumer_id_),
          blending(LayerBlending::None), z_index(0), visible(true) {}
    ~Layer() {
        buffer_item_consumer->Abandon();
    }

    std::shared_ptr<android::BufferItemConsumer> buffer_item_consumer;
    int32_t consumer_id;
    LayerBlending blending;
    int32_t z_index;
    bool visible;
};

struct LayerStack {
    std::vector<std::shared_ptr<Layer>> layers;

    std::shared_ptr<Layer> FindLayer(int32_t consumer_id) {
        for (auto& layer : layers) {
            if (layer->consumer_id == consumer_id) {
                return layer;
            }
        }

        return nullptr;
    }

    bool HasLayers() {
        return !layers.empty();
    }
};

struct Display {
    explicit Display(uint64_t id_) {
        id = id_;
    }

    uint64_t id;
    LayerStack stack;
};

} // namespace Service::Nvnflinger
