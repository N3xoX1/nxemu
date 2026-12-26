// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/result.h"
#include "core/hle/service/mii/mii_types.h"
#include "core/hle/service/mii/types/core_data.h"

namespace Service::Mii {

class StoreData {
public:
    void BuildDefault(uint32_t mii_index);
    void BuildBase(Gender gender);
    void BuildRandom(Age age, Gender gender, Race race);
    void BuildWithCharInfo(const CharInfo& char_info);
    void BuildWithCoreData(const CoreData& in_core_data);
    Result Restore();

    ValidationResult IsValid() const;

    bool IsSpecial() const;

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
    void SetInvalidName();
    void SetChecksum();
    void SetDataChecksum();
    void SetDeviceChecksum();

    Common::UUID GetCreateId() const;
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

    bool operator==(const StoreData& data);

private:
    CoreData core_data{};
    Common::UUID create_id{};
    uint16_t data_crc{};
    uint16_t device_crc{};
};
static_assert(sizeof(StoreData) == 0x44, "StoreData has incorrect size.");
static_assert(std::is_trivially_copyable_v<StoreData>,
              "StoreData type must be trivially copyable.");

struct StoreDataElement {
    StoreData store_data{};
    Source source{};
};
static_assert(sizeof(StoreDataElement) == 0x48, "StoreDataElement has incorrect size.");

}; // namespace Service::Mii
