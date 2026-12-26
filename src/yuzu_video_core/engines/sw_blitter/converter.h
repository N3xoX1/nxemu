// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <span>

#include <cstdint>

#include "yuzu_video_core/gpu.h"

namespace Tegra::Engines::Blitter {

class Converter {
public:
    virtual void ConvertTo(std::span<const uint8_t> input, std::span<float> output) = 0;
    virtual void ConvertFrom(std::span<const float> input, std::span<uint8_t> output) = 0;
    virtual ~Converter() = default;
};

class ConverterFactory {
public:
    ConverterFactory();
    ~ConverterFactory();

    Converter* GetFormatConverter(RenderTargetFormat format);

private:
    Converter* BuildConverter(RenderTargetFormat format);

    struct ConverterFactoryImpl;
    std::unique_ptr<ConverterFactoryImpl> impl;
};

} // namespace Tegra::Engines::Blitter
