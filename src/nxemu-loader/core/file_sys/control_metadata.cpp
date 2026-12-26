// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <algorithm>
#include <zlib.h>

#include "core/file_sys/control_metadata.h"
#include "core/file_sys/vfs/vfs.h"
#include "loader_settings.h"
#include <nxemu-module-spec/base.h>
#include "nxemu-os/os_settings_identifiers.h"
#include <nxemu-core/settings/identifiers.h>
#include "yuzu_common/string_util.h"
#include "common/swap.h"
#include <array>
#include <cstdint>

extern IModuleSettings * g_settings;

namespace FileSys
{

const std::array<const char *, 16> LANGUAGE_NAMES{{
    "AmericanEnglish",
    "BritishEnglish",
    "Japanese",
    "French",
    "German",
    "LatinAmericanSpanish",
    "Spanish",
    "Italian",
    "Dutch",
    "CanadianFrench",
    "Portuguese",
    "Russian",
    "Korean",
    "TraditionalChinese",
    "SimplifiedChinese",
    "BrazilianPortuguese",
}};

std::string LanguageEntry::GetApplicationName() const
{
    return Common::StringFromFixedZeroTerminatedBuffer(application_name.data(), application_name.size());
}

std::string LanguageEntry::GetDeveloperName() const
{
    return Common::StringFromFixedZeroTerminatedBuffer(developer_name.data(), developer_name.size());
}

constexpr std::array<Language, 18> language_to_codes = {{
    Language::Japanese,
    Language::AmericanEnglish,
    Language::French,
    Language::German,
    Language::Italian,
    Language::Spanish,
    Language::SimplifiedChinese,
    Language::Korean,
    Language::Dutch,
    Language::Portuguese,
    Language::Russian,
    Language::TraditionalChinese,
    Language::BritishEnglish,
    Language::CanadianFrench,
    Language::LatinAmericanSpanish,
    Language::SimplifiedChinese,
    Language::TraditionalChinese,
    Language::BrazilianPortuguese,
}};

namespace
{
constexpr uint8_t TitleDataCompressed = 1;

// Since firmware 17 a NACP may store the titles of up to 32 languages as a
// uint16_t size followed by a raw deflate stream, in place of 16 plain entries.
bool InflateTitles(const RawNACP & raw, std::vector<LanguageEntry> & titles)
{
    const uint8_t * data = reinterpret_cast<const uint8_t *>(raw.language_entries.data());
    uint16_t size;
    std::memcpy(&size, data, sizeof(size));
    if (size == 0 || size > sizeof(raw.language_entries) - sizeof(size))
    {
        return false;
    }
    titles.resize(32);
    z_stream stream{};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
    {
        return false;
    }
    stream.next_in = const_cast<Bytef *>(data + sizeof(size));
    stream.avail_in = size;
    stream.next_out = reinterpret_cast<Bytef *>(titles.data());
    stream.avail_out = static_cast<uInt>(titles.size() * sizeof(LanguageEntry));
    const int result = inflate(&stream, Z_FINISH);
    const uLong total = stream.total_out;
    inflateEnd(&stream);
    if (result != Z_STREAM_END || total == 0 || total % sizeof(LanguageEntry) != 0)
    {
        return false;
    }
    titles.resize(total / sizeof(LanguageEntry));
    return true;
}
} // namespace

NACP::NACP() = default;

NACP::NACP(VirtualFile file)
{
    valid = file != nullptr && file->GetSize() == sizeof(raw) &&
            file->ReadObject(&raw) == sizeof(raw);
    if (valid)
    {
        if (raw.titles_data_format == TitleDataCompressed)
        {
            valid = InflateTitles(raw, titles);
        }
        else
        {
            titles.assign(raw.language_entries.begin(), raw.language_entries.end());
        }
    }
    const auto valid_string = [](const auto& buffer) {
        const auto end = std::find(buffer.begin(), buffer.end(), '\0');
        return end != buffer.end() && Common::IsValidUTF8(
            std::string_view(buffer.data(), static_cast<size_t>(end - buffer.begin())));
    };
    valid = valid && std::all_of(titles.begin(), titles.end(),
        [&](const auto& entry) {
            return valid_string(entry.application_name) && valid_string(entry.developer_name);
        }) && valid_string(raw.version_string);
    if (!valid)
    {
        raw = {};
        titles.clear();
    }
    version = Common::StringFromFixedZeroTerminatedBuffer(raw.version_string.data(), raw.version_string.size());
}

NACP::~NACP() = default;

NACP & NACP::operator=(const NACP & other)
{
    if (this != &other)
    {
        raw = other.raw;
        titles = other.titles;
        valid = other.valid;
        version = other.version;
        developer = other.developer;
    }
    return *this;
}

const LanguageEntry & NACP::GetLanguageEntry() const
{
    static const LanguageEntry empty_entry{};
    const size_t language = static_cast<size_t>(language_to_codes[loaderSettings.languageIndex]);
    if (language < titles.size() && !titles[language].GetApplicationName().empty())
    {
        return titles[language];
    }

    for (const LanguageEntry & language_entry : titles)
    {
        if (!language_entry.GetApplicationName().empty())
            return language_entry;
    }

    return titles.empty() ? empty_entry : titles.front();
}

std::string NACP::GetApplicationName() const
{
    return GetLanguageEntry().GetApplicationName();
}

const char * NACP::GetDeveloperName() const
{
    if (developer.empty())
    {
        developer = GetLanguageEntry().GetDeveloperName();
    }
    return developer.c_str();
}

uint64_t NACP::GetTitleId() const
{
    return raw.save_data_owner_id;
}

uint64_t NACP::GetDLCBaseTitleId() const
{
    return raw.dlc_base_title_id;
}

const char * NACP::GetVersionString() const
{
    return version.c_str();
}

uint64_t NACP::GetDefaultNormalSaveSize() const
{
    return raw.user_account_save_data_size;
}

uint64_t NACP::GetDefaultJournalSaveSize() const
{
    return raw.user_account_save_data_journal_size;
}

bool NACP::GetUserAccountSwitchLock() const
{
    return raw.user_account_switch_lock != 0;
}

uint32_t NACP::GetSupportedLanguages() const
{
    return raw.supported_languages;
}

uint64_t NACP::GetDeviceSaveDataSize() const
{
    return raw.device_save_data_size;
}

uint32_t NACP::GetParentalControlFlag() const
{
    return raw.parental_control;
}

uint16_t NACP::GetCacheStorageMaxIndex() const
{
    return raw.cache_storage_max_index;
}

uint64_t NACP::GetCacheStorageDataAndJournalMaxSize() const
{
    return raw.cache_storage_data_and_journal_max_size;
}

std::vector<uint8_t> NACP::GetRawBytes() const
{
    std::vector<uint8_t> out(sizeof(RawNACP));
    std::memcpy(out.data(), &raw, sizeof(RawNACP));
    return out;
}

bool NACP::GetRatingAge(uint8_t * buffer, uint32_t bufferSize) const
{
    if (bufferSize > raw.rating_age.size())
    {
        return false;
    }
    memcpy(buffer, raw.rating_age.data(), bufferSize);
    return true;
}

void NACP::Release()
{
    delete this;
}

} // namespace FileSys
