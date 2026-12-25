// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <vector>
#include <cstdint>
#include "core/hle/result.h"
#include <nxemu-module-spec/operating_system.h>

namespace Service::Glue {

struct ApplicationLaunchProperty {
    uint64_t title_id;
    uint32_t version;
    StorageId base_game_storage_id;
    StorageId update_storage_id;
    uint8_t program_index;
    uint8_t reserved;
};
static_assert(sizeof(ApplicationLaunchProperty) == 0x10,
              "ApplicationLaunchProperty has incorrect size.");

// A class to manage state related to the arp:w and arp:r services, specifically the registration
// and unregistration of launch and control properties.
class ARPManager {
public:
    ARPManager();
    ~ARPManager();

    // Returns the ApplicationLaunchProperty corresponding to the provided title ID if it was
    // previously registered, otherwise ResultProcessIdNotRegistered if it was never registered or
    // ResultInvalidProcessId if the title ID is 0.
    Result GetLaunchProperty(ApplicationLaunchProperty* out_launch_property, uint64_t title_id) const;

    // Returns a vector of the raw bytes of NACP data (necessarily 0x4000 in size) corresponding to
    // the provided title ID if it was previously registered, otherwise ResultProcessIdNotRegistered
    // if it was never registered or ResultInvalidProcessId if the title ID is 0.
    Result GetControlProperty(std::vector<uint8_t>* out_control_property, uint64_t title_id) const;

    // Adds a new entry to the internal database with the provided parameters, returning
    // ResultProcessIdNotRegistered if attempting to re-register a title ID without an intermediate
    // Unregister step, and ResultInvalidProcessId if the title ID is 0.
    Result Register(uint64_t title_id, ApplicationLaunchProperty launch, std::vector<uint8_t> control);

    // Removes the registration for the provided title ID from the database, returning
    // ResultProcessIdNotRegistered if it doesn't exist in the database and ResultInvalidProcessId
    // if the title ID is 0.
    Result Unregister(uint64_t title_id);

    // Removes all entries from the database, always succeeds. Should only be used when resetting
    // system state.
    void ResetAll();

private:
    struct MapEntry;
    std::map<uint64_t, MapEntry> entries;
};

} // namespace Service::Glue
