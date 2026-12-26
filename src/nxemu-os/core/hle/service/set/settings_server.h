// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/service.h"
#include "core/hle/service/set/settings_types.h"

namespace Core {
class System;
}

namespace Service::Set {
using KeyCodeMap = std::array<uint8_t, 0x1000>;

LanguageCode GetLanguageCodeFromIndex(std::size_t idx);

class ISettingsServer final : public ServiceFramework<ISettingsServer> {
public:
    explicit ISettingsServer(Core::System& system_);
    ~ISettingsServer() override;

private:
    Result GetLanguageCode(Out<LanguageCode> out_language_code);

    Result GetAvailableLanguageCodes(Out<int32_t> out_count,
                                     OutArray<LanguageCode, BufferAttr_HipcPointer> language_codes);

    Result MakeLanguageCode(Out<LanguageCode> out_language_code, Language language);

    Result GetAvailableLanguageCodeCount(Out<int32_t> out_count);

    Result GetRegionCode(Out<SystemRegionCode> out_region_code);

    Result GetAvailableLanguageCodes2(
        Out<int32_t> out_count, OutArray<LanguageCode, BufferAttr_HipcMapAlias> language_codes);

    Result GetAvailableLanguageCodeCount2(Out<int32_t> out_count);

    Result GetKeyCodeMap(OutLargeData<KeyCodeMap, BufferAttr_HipcMapAlias> out_key_code_map);

    Result GetQuestFlag(Out<bool> out_quest_flag);

    Result GetKeyCodeMap2(OutLargeData<KeyCodeMap, BufferAttr_HipcMapAlias> out_key_code_map);

    Result GetDeviceNickName(
        OutLargeData<std::array<uint8_t, 0x80>, BufferAttr_HipcMapAlias> out_device_name);

    Result GetKeyCodeMapByPort(
        OutLargeData<KeyCodeMap, BufferAttr_HipcMapAlias> out_key_code_map, uint32_t port);
};

} // namespace Service::Set
