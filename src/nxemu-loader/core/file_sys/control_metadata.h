// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "common/swap.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys {

// A localized entry containing strings within the NACP.
// One for each language of type Language.
struct LanguageEntry {
    std::array<char, 0x200> application_name;
    std::array<char, 0x100> developer_name;

    std::string GetApplicationName() const;
    std::string GetDeveloperName() const;
};
static_assert(sizeof(LanguageEntry) == 0x300, "LanguageEntry has incorrect size.");

// The raw file format of a NACP file.
struct RawNACP {
    std::array<LanguageEntry, 16> language_entries;
    std::array<uint8_t, 0x25> isbn;
    uint8_t startup_user_account;
    uint8_t user_account_switch_lock;
    uint8_t addon_content_registration_type;
    u32_le application_attribute;
    u32_le supported_languages;
    u32_le parental_control;
    bool screenshot_enabled;
    uint8_t video_capture_mode;
    bool data_loss_confirmation;
    INSERT_PADDING_BYTES(1);
    u64_le presence_group_id;
    std::array<uint8_t, 0x20> rating_age;
    std::array<char, 0x10> version_string;
    u64_le dlc_base_title_id;
    u64_le save_data_owner_id;
    u64_le user_account_save_data_size;
    u64_le user_account_save_data_journal_size;
    u64_le device_save_data_size;
    u64_le device_save_data_journal_size;
    u64_le bcat_delivery_cache_storage_size;
    char application_error_code_category[8];
    std::array<u64_le, 0x8> local_communication;
    uint8_t logo_type;
    uint8_t logo_handling;
    bool runtime_add_on_content_install;
    INSERT_PADDING_BYTES(5);
    u64_le seed_for_pseudo_device_id;
    std::array<uint8_t, 0x41> bcat_passphrase;
    INSERT_PADDING_BYTES(7);
    u64_le user_account_save_data_max_size;
    u64_le user_account_save_data_max_journal_size;
    u64_le device_save_data_max_size;
    u64_le device_save_data_max_journal_size;
    u64_le temporary_storage_size;
    u64_le cache_storage_size;
    u64_le cache_storage_journal_size;
    u64_le cache_storage_data_and_journal_max_size;
    u16_le cache_storage_max_index;
    INSERT_PADDING_BYTES(0x8B);
    uint8_t titles_data_format; // 1: language_entries holds a uint16_t size + raw deflate stream (firmware 17+)
    INSERT_PADDING_BYTES(0xDEA);
};
static_assert(sizeof(RawNACP) == 0x4000, "RawNACP has incorrect size.");
static_assert(offsetof(RawNACP, titles_data_format) == 0x3215, "RawNACP titles_data_format has incorrect offset.");

// A language on the NX. These are for names and icons.
enum class Language : uint8_t {
    AmericanEnglish = 0,
    BritishEnglish = 1,
    Japanese = 2,
    French = 3,
    German = 4,
    LatinAmericanSpanish = 5,
    Spanish = 6,
    Italian = 7,
    Dutch = 8,
    CanadianFrench = 9,
    Portuguese = 10,
    Russian = 11,
    Korean = 12,
    TraditionalChinese = 13,
    SimplifiedChinese = 14,
    BrazilianPortuguese = 15,

    Default = 255,
};

extern const std::array<const char*, 16> LANGUAGE_NAMES;

// A class representing the format used by NX metadata files, typically named Control.nacp.
// These store application name, dev name, title id, and other miscellaneous data.
class NACP :
    public IFileSysNACP
{
public:
    explicit NACP();
    explicit NACP(VirtualFile file);
    ~NACP();

    NACP& operator=(const NACP& other);

    const LanguageEntry& GetLanguageEntry() const;
    std::string GetApplicationName() const;
    uint64_t GetTitleId() const;
    uint64_t GetDLCBaseTitleId() const;
    uint64_t GetDefaultNormalSaveSize() const;
    uint64_t GetDefaultJournalSaveSize() const;
    std::vector<uint8_t> GetRawBytes() const;
    bool IsValid() const { return valid; }
    uint64_t GetDeviceSaveDataSize() const;

    //IFileSysNACP
    uint32_t GetSupportedLanguages() const override;
    uint32_t GetParentalControlFlag() const override;
    uint16_t GetCacheStorageMaxIndex() const override;
    uint64_t GetCacheStorageDataAndJournalMaxSize() const override;
    bool GetUserAccountSwitchLock() const override;
    bool GetRatingAge(uint8_t* buffer, uint32_t bufferSize) const override;
    const char * GetVersionString() const override;
    const char * GetDeveloperName() const override;
    void Release() override;

private:
    std::string version;
    mutable std::string developer;
    RawNACP raw{};
    std::vector<LanguageEntry> titles;
    bool valid{};
};

} // namespace FileSys
