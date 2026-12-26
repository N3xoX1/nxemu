// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/mii/mii_types.h"

namespace Service::Mii {
class CharInfo;

struct StoreDataBitFields {
    union {
        uint32_t word_0{};

        BitField<0, 8, uint32_t> hair_type;
        BitField<8, 7, uint32_t> height;
        BitField<15, 1, uint32_t> mole_type;
        BitField<16, 7, uint32_t> build;
        BitField<23, 1, uint32_t> hair_flip;
        BitField<24, 7, uint32_t> hair_color;
        BitField<31, 1, uint32_t> type;
    };

    union {
        uint32_t word_1{};

        BitField<0, 7, uint32_t> eye_color;
        BitField<7, 1, uint32_t> gender;
        BitField<8, 7, uint32_t> eyebrow_color;
        BitField<16, 7, uint32_t> mouth_color;
        BitField<24, 7, uint32_t> beard_color;
    };

    union {
        uint32_t word_2{};

        BitField<0, 7, uint32_t> glasses_color;
        BitField<8, 6, uint32_t> eye_type;
        BitField<14, 2, uint32_t> region_move;
        BitField<16, 6, uint32_t> mouth_type;
        BitField<22, 2, uint32_t> font_region;
        BitField<24, 5, uint32_t> eye_y;
        BitField<29, 3, uint32_t> glasses_scale;
    };

    union {
        uint32_t word_3{};

        BitField<0, 5, uint32_t> eyebrow_type;
        BitField<5, 3, uint32_t> mustache_type;
        BitField<8, 5, uint32_t> nose_type;
        BitField<13, 3, uint32_t> beard_type;
        BitField<16, 5, uint32_t> nose_y;
        BitField<21, 3, uint32_t> mouth_aspect;
        BitField<24, 5, uint32_t> mouth_y;
        BitField<29, 3, uint32_t> eyebrow_aspect;
    };

    union {
        uint32_t word_4{};

        BitField<0, 5, uint32_t> mustache_y;
        BitField<5, 3, uint32_t> eye_rotate;
        BitField<8, 5, uint32_t> glasses_y;
        BitField<13, 3, uint32_t> eye_aspect;
        BitField<16, 5, uint32_t> mole_x;
        BitField<21, 3, uint32_t> eye_scale;
        BitField<24, 5, uint32_t> mole_y;
    };

    union {
        uint32_t word_5{};

        BitField<0, 5, uint32_t> glasses_type;
        BitField<8, 4, uint32_t> favorite_color;
        BitField<12, 4, uint32_t> faceline_type;
        BitField<16, 4, uint32_t> faceline_color;
        BitField<20, 4, uint32_t> faceline_wrinkle;
        BitField<24, 4, uint32_t> faceline_makeup;
        BitField<28, 4, uint32_t> eye_x;
    };

    union {
        uint32_t word_6{};

        BitField<0, 4, uint32_t> eyebrow_scale;
        BitField<4, 4, uint32_t> eyebrow_rotate;
        BitField<8, 4, uint32_t> eyebrow_x;
        BitField<12, 4, uint32_t> eyebrow_y;
        BitField<16, 4, uint32_t> nose_scale;
        BitField<20, 4, uint32_t> mouth_scale;
        BitField<24, 4, uint32_t> mustache_scale;
        BitField<28, 4, uint32_t> mole_scale;
    };
};
static_assert(sizeof(StoreDataBitFields) == 0x1c, "StoreDataBitFields has incorrect size.");
static_assert(std::is_trivially_copyable_v<StoreDataBitFields>,
              "StoreDataBitFields is not trivially copyable.");

class CoreData {
public:
    void SetDefault();
    void BuildRandom(Age age, Gender gender, Race race);
    void BuildFromCharInfo(const CharInfo& char_info);

    ValidationResult IsValid() const;

    void SetFontRegion(FontRegion value);
    void SetFavoriteColor(FavoriteColor value);
    void SetGender(Gender value);
    void SetHeight(uint8_t value);
    void SetBuild(uint8_t value);
    void SetType(uint8_t value);
    void SetRegionMove(uint8_t value);
    void SetFacelineType(FacelineType value);
    void SetFacelineColor(FacelineColor value);
    void SetFacelineWrinkle(FacelineWrinkle value);
    void SetFacelineMake(FacelineMake value);
    void SetHairType(HairType value);
    void SetHairColor(CommonColor value);
    void SetHairFlip(HairFlip value);
    void SetEyeType(EyeType value);
    void SetEyeColor(CommonColor value);
    void SetEyeScale(uint8_t value);
    void SetEyeAspect(uint8_t value);
    void SetEyeRotate(uint8_t value);
    void SetEyeX(uint8_t value);
    void SetEyeY(uint8_t value);
    void SetEyebrowType(EyebrowType value);
    void SetEyebrowColor(CommonColor value);
    void SetEyebrowScale(uint8_t value);
    void SetEyebrowAspect(uint8_t value);
    void SetEyebrowRotate(uint8_t value);
    void SetEyebrowX(uint8_t value);
    void SetEyebrowY(uint8_t value);
    void SetNoseType(NoseType value);
    void SetNoseScale(uint8_t value);
    void SetNoseY(uint8_t value);
    void SetMouthType(MouthType value);
    void SetMouthColor(CommonColor value);
    void SetMouthScale(uint8_t value);
    void SetMouthAspect(uint8_t value);
    void SetMouthY(uint8_t value);
    void SetBeardColor(CommonColor value);
    void SetBeardType(BeardType value);
    void SetMustacheType(MustacheType value);
    void SetMustacheScale(uint8_t value);
    void SetMustacheY(uint8_t value);
    void SetGlassType(GlassType value);
    void SetGlassColor(CommonColor value);
    void SetGlassScale(uint8_t value);
    void SetGlassY(uint8_t value);
    void SetMoleType(MoleType value);
    void SetMoleScale(uint8_t value);
    void SetMoleX(uint8_t value);
    void SetMoleY(uint8_t value);
    void SetNickname(Nickname nickname);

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
    Nickname GetNickname() const;
    Nickname GetDefaultNickname() const;
    Nickname GetInvalidNickname() const;

private:
    StoreDataBitFields data{};
    Nickname name{};
};
static_assert(sizeof(CoreData) == 0x30, "CoreData has incorrect size.");
static_assert(std::is_trivially_copyable_v<CoreData>, "CoreData type must be trivially copyable.");

}; // namespace Service::Mii
