// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/mii/mii_types.h"

namespace Service::Mii {
class StoreData;

// This is nn::mii::detail::CharInfoRaw
class CharInfo {
public:
    void SetFromStoreData(const StoreData& store_data_raw);

    ValidationResult Verify() const;

    Common::UUID GetCreateId() const;
    Nickname GetNickname() const;
    void SetNickname(const Nickname& nickname);
    FontRegion GetFontRegion() const;
    FavoriteColor GetFavoriteColor() const;
    Gender GetGender() const;
    uint8_t GetHeight() const;
    uint8_t GetBuild() const;
    uint8_t GetType() const;
    uint8_t GetRegionMove() const;
    FacelineType GetFacelineType() const;
    FacelineColor GetFacelineColor() const;
    FacelineWrinkle GetFacelineWrinkle() const;
    FacelineMake GetFacelineMake() const;
    HairType GetHairType() const;
    CommonColor GetHairColor() const;
    HairFlip GetHairFlip() const;
    EyeType GetEyeType() const;
    CommonColor GetEyeColor() const;
    uint8_t GetEyeScale() const;
    uint8_t GetEyeAspect() const;
    uint8_t GetEyeRotate() const;
    uint8_t GetEyeX() const;
    uint8_t GetEyeY() const;
    EyebrowType GetEyebrowType() const;
    CommonColor GetEyebrowColor() const;
    uint8_t GetEyebrowScale() const;
    uint8_t GetEyebrowAspect() const;
    uint8_t GetEyebrowRotate() const;
    uint8_t GetEyebrowX() const;
    uint8_t GetEyebrowY() const;
    NoseType GetNoseType() const;
    uint8_t GetNoseScale() const;
    uint8_t GetNoseY() const;
    MouthType GetMouthType() const;
    CommonColor GetMouthColor() const;
    uint8_t GetMouthScale() const;
    uint8_t GetMouthAspect() const;
    uint8_t GetMouthY() const;
    CommonColor GetBeardColor() const;
    BeardType GetBeardType() const;
    MustacheType GetMustacheType() const;
    uint8_t GetMustacheScale() const;
    uint8_t GetMustacheY() const;
    GlassType GetGlassType() const;
    CommonColor GetGlassColor() const;
    uint8_t GetGlassScale() const;
    uint8_t GetGlassY() const;
    MoleType GetMoleType() const;
    uint8_t GetMoleScale() const;
    uint8_t GetMoleX() const;
    uint8_t GetMoleY() const;

    bool operator==(const CharInfo& info);

private:
    Common::UUID create_id{};
    Nickname name{};
    uint16_t null_terminator{};
    FontRegion font_region{};
    FavoriteColor favorite_color{};
    Gender gender{};
    uint8_t height{};
    uint8_t build{};
    uint8_t type{};
    uint8_t region_move{};
    FacelineType faceline_type{};
    FacelineColor faceline_color{};
    FacelineWrinkle faceline_wrinkle{};
    FacelineMake faceline_make{};
    HairType hair_type{};
    CommonColor hair_color{};
    HairFlip hair_flip{};
    EyeType eye_type{};
    CommonColor eye_color{};
    uint8_t eye_scale{};
    uint8_t eye_aspect{};
    uint8_t eye_rotate{};
    uint8_t eye_x{};
    uint8_t eye_y{};
    EyebrowType eyebrow_type{};
    CommonColor eyebrow_color{};
    uint8_t eyebrow_scale{};
    uint8_t eyebrow_aspect{};
    uint8_t eyebrow_rotate{};
    uint8_t eyebrow_x{};
    uint8_t eyebrow_y{};
    NoseType nose_type{};
    uint8_t nose_scale{};
    uint8_t nose_y{};
    MouthType mouth_type{};
    CommonColor mouth_color{};
    uint8_t mouth_scale{};
    uint8_t mouth_aspect{};
    uint8_t mouth_y{};
    CommonColor beard_color{};
    BeardType beard_type{};
    MustacheType mustache_type{};
    uint8_t mustache_scale{};
    uint8_t mustache_y{};
    GlassType glass_type{};
    CommonColor glass_color{};
    uint8_t glass_scale{};
    uint8_t glass_y{};
    MoleType mole_type{};
    uint8_t mole_scale{};
    uint8_t mole_x{};
    uint8_t mole_y{};
    uint8_t padding{};
};
static_assert(sizeof(CharInfo) == 0x58, "CharInfo has incorrect size.");
static_assert(std::has_unique_object_representations_v<CharInfo>,
              "All bits of CharInfo must contribute to its value.");

struct CharInfoElement {
    CharInfo char_info{};
    Source source{};
};
static_assert(sizeof(CharInfoElement) == 0x5c, "CharInfoElement has incorrect size.");

}; // namespace Service::Mii
