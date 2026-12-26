// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <unordered_map>

#include "yuzu_common/fs/fs.h"
#include "core/hle/result.h"
#include "core/hle/service/caps/caps_types.h"

namespace Core {
class System;
}

namespace std {
// Hash used to create lists from AlbumFileId data
template <>
struct hash<Service::Capture::AlbumFileId> {
    size_t operator()(const Service::Capture::AlbumFileId& pad_id) const noexcept {
        uint64_t hash_value = (static_cast<uint64_t>(pad_id.date.year) << 8);
        hash_value ^= (static_cast<uint64_t>(pad_id.date.month) << 7);
        hash_value ^= (static_cast<uint64_t>(pad_id.date.day) << 6);
        hash_value ^= (static_cast<uint64_t>(pad_id.date.hour) << 5);
        hash_value ^= (static_cast<uint64_t>(pad_id.date.minute) << 4);
        hash_value ^= (static_cast<uint64_t>(pad_id.date.second) << 3);
        hash_value ^= (static_cast<uint64_t>(pad_id.date.unique_id) << 2);
        hash_value ^= (static_cast<uint64_t>(pad_id.storage) << 1);
        hash_value ^= static_cast<uint64_t>(pad_id.type);
        return static_cast<size_t>(hash_value);
    }
};

} // namespace std

namespace Service::Capture {

class AlbumManager {
public:
    explicit AlbumManager(Core::System& system_);
    ~AlbumManager();

    Result DeleteAlbumFile(const AlbumFileId& file_id);
    Result IsAlbumMounted(AlbumStorage storage);
    Result GetAlbumFileList(std::span<AlbumEntry> out_entries, uint64_t& out_entries_count,
                            AlbumStorage storage, uint8_t flags) const;
    Result GetAlbumFileList(std::span<ApplicationAlbumFileEntry> out_entries,
                            uint64_t& out_entries_count, ContentType content_type, int64_t start_posix_time,
                            int64_t end_posix_time, uint64_t aruid) const;
    Result GetAlbumFileList(std::span<ApplicationAlbumEntry> out_entries, uint64_t& out_entries_count,
                            ContentType content_type, AlbumFileDateTime start_date,
                            AlbumFileDateTime end_date, uint64_t aruid) const;
    Result GetAutoSavingStorage(bool& out_is_autosaving) const;
    Result LoadAlbumScreenShotImage(LoadAlbumScreenShotImageOutput& out_image_output,
                                    std::span<uint8_t> out_image, const AlbumFileId& file_id,
                                    const ScreenShotDecodeOption& decoder_options) const;
    Result LoadAlbumScreenShotThumbnail(LoadAlbumScreenShotImageOutput& out_image_output,
                                        std::span<uint8_t> out_image, const AlbumFileId& file_id,
                                        const ScreenShotDecodeOption& decoder_options) const;

    Result SaveScreenShot(ApplicationAlbumEntry& out_entry, const ScreenShotAttribute& attribute,
                          AlbumReportOption report_option, std::span<const uint8_t> image_data,
                          uint64_t aruid);
    Result SaveScreenShot(ApplicationAlbumEntry& out_entry, const ScreenShotAttribute& attribute,
                          AlbumReportOption report_option, const ApplicationData& app_data,
                          std::span<const uint8_t> image_data, uint64_t aruid);
    Result SaveEditedScreenShot(ApplicationAlbumEntry& out_entry,
                                const ScreenShotAttribute& attribute, const AlbumFileId& file_id,
                                std::span<const uint8_t> image_data);

    void FlipVerticallyOnWrite(bool flip);

private:
    static constexpr std::size_t NandAlbumFileLimit = 1000;
    static constexpr std::size_t SdAlbumFileLimit = 10000;

    void FindScreenshots();
    Result GetFile(std::filesystem::path& out_path, const AlbumFileId& file_id) const;
    Result GetAlbumEntry(AlbumEntry& out_entry, const std::filesystem::path& path) const;
    Result LoadImage(std::span<uint8_t> out_image, const std::filesystem::path& path, int width,
                     int height, ScreenShotDecoderFlag flag) const;
    Result SaveImage(ApplicationAlbumEntry& out_entry, std::span<const uint8_t> image, uint64_t title_id,
                     const AlbumFileDateTime& date) const;

    AlbumFileDateTime ConvertToAlbumDateTime(uint64_t posix_time) const;

    bool is_mounted{};
    std::unordered_map<AlbumFileId, std::filesystem::path> album_files;

    Core::System& system;
};

} // namespace Service::Capture
