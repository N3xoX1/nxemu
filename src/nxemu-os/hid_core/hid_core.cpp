// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "hid_core/movie/movie_input.h"
#include "module_common/assert_format.h"

namespace Core::HID {

HIDCore::HIDCore(IInput& input_) :
    input{std::make_unique<Movie::MovieInput>(input_, *this)},
    player_1{std::make_unique<EmulatedController>(NpadIdType::Player1, input->Controller(0))},
    player_2{std::make_unique<EmulatedController>(NpadIdType::Player2, input->Controller(1))},
    player_3{std::make_unique<EmulatedController>(NpadIdType::Player3, input->Controller(2))},
    player_4{std::make_unique<EmulatedController>(NpadIdType::Player4, input->Controller(3))},
    player_5{std::make_unique<EmulatedController>(NpadIdType::Player5, input->Controller(4))},
    player_6{std::make_unique<EmulatedController>(NpadIdType::Player6, input->Controller(5))},
    player_7{std::make_unique<EmulatedController>(NpadIdType::Player7, input->Controller(6))},
    player_8{std::make_unique<EmulatedController>(NpadIdType::Player8, input->Controller(7))},
    other{std::make_unique<EmulatedController>(NpadIdType::Other, input->Controller(INPUT_PLAYER_OTHER))},
    handheld{std::make_unique<EmulatedController>(NpadIdType::Handheld, input->Controller(INPUT_PLAYER_HANDHELD))}
{
}

HIDCore::~HIDCore() = default;

EmulatedController* HIDCore::GetEmulatedController(NpadIdType npad_id_type)
{
    switch (npad_id_type) {
    case NpadIdType::Player1:
        return player_1.get();
    case NpadIdType::Player2:
        return player_2.get();
    case NpadIdType::Player3:
        return player_3.get();
    case NpadIdType::Player4:
        return player_4.get();
    case NpadIdType::Player5:
        return player_5.get();
    case NpadIdType::Player6:
        return player_6.get();
    case NpadIdType::Player7:
        return player_7.get();
    case NpadIdType::Player8:
        return player_8.get();
    case NpadIdType::Other:
        return other.get();
    case NpadIdType::Handheld:
        return handheld.get();
    case NpadIdType::Invalid:
    default:
        ASSERT_MSG(false, "Invalid NpadIdType={}", npad_id_type);
        return nullptr;
    }
}

const EmulatedController* HIDCore::GetEmulatedController(NpadIdType npad_id_type) const {
    switch (npad_id_type) {
    case NpadIdType::Player1:
        return player_1.get();
    case NpadIdType::Player2:
        return player_2.get();
    case NpadIdType::Player3:
        return player_3.get();
    case NpadIdType::Player4:
        return player_4.get();
    case NpadIdType::Player5:
        return player_5.get();
    case NpadIdType::Player6:
        return player_6.get();
    case NpadIdType::Player7:
        return player_7.get();
    case NpadIdType::Player8:
        return player_8.get();
    case NpadIdType::Other:
        return other.get();
    case NpadIdType::Handheld:
        return handheld.get();
    case NpadIdType::Invalid:
    default:
        ASSERT_MSG(false, "Invalid NpadIdType={}", npad_id_type);
        return nullptr;
    }
}
IInput& HIDCore::Input() const {
    return *input;
}

Movie::MovieInput& HIDCore::MovieInput() const {
    return *input;
}

EmulatedController* HIDCore::GetEmulatedControllerByIndex(std::size_t index) {
    return GetEmulatedController(Service::HID::IndexToNpadIdType(index));
}

const EmulatedController* HIDCore::GetEmulatedControllerByIndex(std::size_t index) const {
    return GetEmulatedController(Service::HID::IndexToNpadIdType(index));
}

void HIDCore::SetSupportedStyleTag(NpadStyleTag style_tag) {
    supported_style_tag.raw = style_tag.raw;
    player_1->SetSupportedNpadStyleTag(supported_style_tag);
    player_2->SetSupportedNpadStyleTag(supported_style_tag);
    player_3->SetSupportedNpadStyleTag(supported_style_tag);
    player_4->SetSupportedNpadStyleTag(supported_style_tag);
    player_5->SetSupportedNpadStyleTag(supported_style_tag);
    player_6->SetSupportedNpadStyleTag(supported_style_tag);
    player_7->SetSupportedNpadStyleTag(supported_style_tag);
    player_8->SetSupportedNpadStyleTag(supported_style_tag);
    other->SetSupportedNpadStyleTag(supported_style_tag);
    handheld->SetSupportedNpadStyleTag(supported_style_tag);
}

NpadStyleTag HIDCore::GetSupportedStyleTag() const {
    return supported_style_tag;
}

int8_t HIDCore::GetPlayerCount() const {
    int8_t active_players = 0;
    for (std::size_t player_index = 0; player_index < available_controllers - 2; ++player_index) {
        const auto* const controller = GetEmulatedControllerByIndex(player_index);
        if (controller->IsConnected()) {
            active_players++;
        }
    }
    return active_players;
}

NpadIdType HIDCore::GetFirstNpadId() const {
    for (std::size_t player_index = 0; player_index < available_controllers; ++player_index) {
        const auto* const controller = GetEmulatedControllerByIndex(player_index);
        if (controller->IsConnected()) {
            return controller->GetNpadIdType();
        }
    }
    return NpadIdType::Player1;
}

NpadIdType HIDCore::GetFirstDisconnectedNpadId() const {
    for (std::size_t player_index = 0; player_index < available_controllers; ++player_index) {
        const auto* const controller = GetEmulatedControllerByIndex(player_index);
        if (!controller->IsConnected()) {
            return controller->GetNpadIdType();
        }
    }
    return NpadIdType::Player1;
}

void HIDCore::SetLastActiveController(NpadIdType npad_id) {
    last_active_controller = npad_id;
}

NpadIdType HIDCore::GetLastActiveController() const {
    return last_active_controller;
}

void HIDCore::ApplyPlayerSettings() {
    // The input module loads the mapped devices itself, only the player settings are applied
    player_1->ApplySettings();
    player_2->ApplySettings();
    player_3->ApplySettings();
    player_4->ApplySettings();
    player_5->ApplySettings();
    player_6->ApplySettings();
    player_7->ApplySettings();
    player_8->ApplySettings();
    other->ApplySettings();
    handheld->ApplySettings();
}

} // namespace Core::HID
