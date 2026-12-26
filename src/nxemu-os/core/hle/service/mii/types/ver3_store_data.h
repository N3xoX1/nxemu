// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/mii/mii_types.h"

namespace Service::Mii {
class StoreData;

// This is nn::mii::Ver3StoreData
// Based on citra HLE::Applets::MiiData and PretendoNetwork.
// https://github.com/citra-emu/citra/blob/master/src/core/hle/applets/mii_selector.h#L48
// https://github.com/PretendoNetwork/mii-js/blob/master/mii.js#L299

struct NfpStoreDataExtension {
    void SetFromStoreData(const StoreData& store_data);

    uint8_t faceline_color;
    uint8_t hair_color;
    uint8_t eye_color;
    uint8_t eyebrow_color;
    uint8_t mouth_color;
    uint8_t beard_color;
    uint8_t glass_color;
    uint8_t glass_type;
};
static_assert(sizeof(NfpStoreDataExtension) == 0x8, "NfpStoreDataExtension is an invalid size");

#pragma pack(push, 4)
class Ver3StoreData {
public:
    void BuildToStoreData(StoreData& out_store_data) const;
    void BuildFromStoreData(const StoreData& store_data);

    uint32_t IsValid() const;

    uint8_t version;
    union {
        uint8_t raw;

        BitField<0, 1, uint8_t> allow_copying;
        BitField<1, 1, uint8_t> profanity_flag;
        BitField<2, 2, uint8_t> region_lock;
        BitField<4, 2, uint8_t> font_region;
    } region_information;
    u16_be mii_id;
    u64_be system_id;
    u32_be specialness_and_creation_date;
    std::array<uint8_t, 6> creator_mac;
    u16_be padding;
    union {
        uint16_t raw;

        BitField<0, 1, uint16_t> gender;
        BitField<1, 4, uint16_t> birth_month;
        BitField<5, 5, uint16_t> birth_day;
        BitField<10, 4, uint16_t> favorite_color;
        BitField<14, 1, uint16_t> favorite;
    } mii_information;
    Nickname mii_name;
    uint8_t height;
    uint8_t build;
    union {
        uint8_t raw;

        BitField<0, 1, uint8_t> disable_sharing;
        BitField<1, 4, uint8_t> faceline_type;
        BitField<5, 3, uint8_t> faceline_color;
    } appearance_bits1;
    union {
        uint8_t raw;

        BitField<0, 4, uint8_t> faceline_wrinkle;
        BitField<4, 4, uint8_t> faceline_make;
    } appearance_bits2;
    uint8_t hair_type;
    union {
        uint8_t raw;

        BitField<0, 3, uint8_t> hair_color;
        BitField<3, 1, uint8_t> hair_flip;
    } appearance_bits3;
    union {
        uint32_t raw;

        BitField<0, 6, uint32_t> eye_type;
        BitField<6, 3, uint32_t> eye_color;
        BitField<9, 4, uint32_t> eye_scale;
        BitField<13, 3, uint32_t> eye_aspect;
        BitField<16, 5, uint32_t> eye_rotate;
        BitField<21, 4, uint32_t> eye_x;
        BitField<25, 5, uint32_t> eye_y;
    } appearance_bits4;
    union {
        uint32_t raw;

        BitField<0, 5, uint32_t> eyebrow_type;
        BitField<5, 3, uint32_t> eyebrow_color;
        BitField<8, 4, uint32_t> eyebrow_scale;
        BitField<12, 3, uint32_t> eyebrow_aspect;
        BitField<16, 4, uint32_t> eyebrow_rotate;
        BitField<21, 4, uint32_t> eyebrow_x;
        BitField<25, 5, uint32_t> eyebrow_y;
    } appearance_bits5;
    union {
        uint16_t raw;

        BitField<0, 5, uint16_t> nose_type;
        BitField<5, 4, uint16_t> nose_scale;
        BitField<9, 5, uint16_t> nose_y;
    } appearance_bits6;
    union {
        uint16_t raw;

        BitField<0, 6, uint16_t> mouth_type;
        BitField<6, 3, uint16_t> mouth_color;
        BitField<9, 4, uint16_t> mouth_scale;
        BitField<13, 3, uint16_t> mouth_aspect;
    } appearance_bits7;
    union {
        uint8_t raw;

        BitField<0, 5, uint8_t> mouth_y;
        BitField<5, 3, uint8_t> mustache_type;
    } appearance_bits8;
    uint8_t allow_copying;
    union {
        uint16_t raw;

        BitField<0, 3, uint16_t> beard_type;
        BitField<3, 3, uint16_t> beard_color;
        BitField<6, 4, uint16_t> mustache_scale;
        BitField<10, 5, uint16_t> mustache_y;
    } appearance_bits9;
    union {
        uint16_t raw;

        BitField<0, 4, uint16_t> glass_type;
        BitField<4, 3, uint16_t> glass_color;
        BitField<7, 4, uint16_t> glass_scale;
        BitField<11, 5, uint16_t> glass_y;
    } appearance_bits10;
    union {
        uint16_t raw;

        BitField<0, 1, uint16_t> mole_type;
        BitField<1, 4, uint16_t> mole_scale;
        BitField<5, 5, uint16_t> mole_x;
        BitField<10, 5, uint16_t> mole_y;
    } appearance_bits11;

    Nickname author_name;
    INSERT_PADDING_BYTES(0x2);
    u16_be crc;
};
static_assert(sizeof(Ver3StoreData) == 0x60, "Ver3StoreData is an invalid size");
#pragma pack(pop)

}; // namespace Service::Mii
