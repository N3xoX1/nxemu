// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/result.h"
#include "core/hle/service/mii/types/store_data.h"

namespace Service::Mii {

constexpr std::size_t MaxDatabaseLength{100};
constexpr uint32_t MiiMagic{0xa523b78f};
constexpr uint32_t DatabaseMagic{0x4244464e}; // NFDB

class NintendoFigurineDatabase {
public:
    /// Returns the total mii count.
    uint8_t GetDatabaseLength() const;

    /// Returns true if database is full.
    bool IsFull() const;

    /// Returns the mii of the specified index.
    StoreData Get(std::size_t index) const;

    /// Returns the total mii count. Ignoring special mii.
    uint32_t GetCount(const DatabaseSessionMetadata& metadata) const;

    /// Returns the index of a mii. If the mii isn't found returns false.
    bool GetIndexByCreatorId(uint32_t& out_index, const Common::UUID& create_id) const;

    /// Moves the location of a specific mii.
    Result Move(uint32_t current_index, uint32_t new_index);

    /// Replaces mii with new data.
    void Replace(uint32_t index, const StoreData& store_data);

    /// Adds a new mii to the end of the database.
    void Add(const StoreData& store_data);

    /// Removes mii from database and shifts left the remainding data.
    void Delete(uint32_t index);

    /// Deletes all contents with a fresh database
    void CleanDatabase();

    /// Intentionally sets a bad checksum
    void CorruptCrc();

    /// Returns success if database is valid otherwise returns the corresponding error code.
    Result CheckIntegrity();

private:
    /// Returns the checksum of the database
    uint16_t GenerateDatabaseCrc();

    uint32_t magic{}; // 'NFDB'
    std::array<StoreData, MaxDatabaseLength> miis{};
    uint8_t version{};
    uint8_t database_length{};
    uint16_t crc{};
};
static_assert(sizeof(NintendoFigurineDatabase) == 0x1A98,
              "NintendoFigurineDatabase has incorrect size.");

}; // namespace Service::Mii
