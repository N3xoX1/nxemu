// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "core/hle/service/mii/mii_types.h"

namespace Service::Mii::RawData {

struct RandomMiiValues {
    std::array<uint8_t, 188> values{};
};
static_assert(sizeof(RandomMiiValues) == 0xbc, "RandomMiiValues has incorrect size.");

struct RandomMiiData4 {
    uint32_t gender{};
    uint32_t age{};
    uint32_t race{};
    uint32_t values_count{};
    std::array<uint32_t, 47> values{};
};
static_assert(sizeof(RandomMiiData4) == 0xcc, "RandomMiiData4 has incorrect size.");

struct RandomMiiData3 {
    uint32_t arg_1;
    uint32_t arg_2;
    uint32_t values_count;
    std::array<uint32_t, 47> values{};
};
static_assert(sizeof(RandomMiiData3) == 0xc8, "RandomMiiData3 has incorrect size.");

struct RandomMiiData2 {
    uint32_t arg_1;
    uint32_t values_count;
    std::array<uint32_t, 47> values{};
};
static_assert(sizeof(RandomMiiData2) == 0xc4, "RandomMiiData2 has incorrect size.");

extern const std::array<Service::Mii::DefaultMii, 2> BaseMii;
extern const std::array<Service::Mii::DefaultMii, 6> DefaultMii;

extern const std::array<uint8_t, 62> EyeRotateLookup;
extern const std::array<uint8_t, 24> EyebrowRotateLookup;

extern const std::array<RandomMiiData4, 18> RandomMiiFaceline;
extern const std::array<RandomMiiData3, 6> RandomMiiFacelineColor;
extern const std::array<RandomMiiData4, 18> RandomMiiFacelineWrinkle;
extern const std::array<RandomMiiData4, 18> RandomMiiFacelineMakeup;
extern const std::array<RandomMiiData4, 18> RandomMiiHairType;
extern const std::array<RandomMiiData3, 9> RandomMiiHairColor;
extern const std::array<RandomMiiData4, 18> RandomMiiEyeType;
extern const std::array<RandomMiiData2, 3> RandomMiiEyeColor;
extern const std::array<RandomMiiData4, 18> RandomMiiEyebrowType;
extern const std::array<RandomMiiData4, 18> RandomMiiNoseType;
extern const std::array<RandomMiiData4, 18> RandomMiiMouthType;
extern const std::array<RandomMiiData2, 3> RandomMiiGlassType;

uint8_t FromVer3GetFacelineColor(uint8_t color);
uint8_t FromVer3GetHairColor(uint8_t color);
uint8_t FromVer3GetEyeColor(uint8_t color);
uint8_t FromVer3GetMouthlineColor(uint8_t color);
uint8_t FromVer3GetGlassColor(uint8_t color);
uint8_t FromVer3GetGlassType(uint8_t type);

FacelineColor GetFacelineColorFromVer3(uint32_t color);
CommonColor GetHairColorFromVer3(uint32_t color);
CommonColor GetEyeColorFromVer3(uint32_t color);
CommonColor GetMouthColorFromVer3(uint32_t color);
CommonColor GetGlassColorFromVer3(uint32_t color);

} // namespace Service::Mii::RawData
