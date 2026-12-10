// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <yuzu_common/scope_exit.h>

#include "yuzu_hid_core/frontend/emulated_controller.h"
#include "yuzu_hid_core/hid_util.h"

namespace Core::HID
{
namespace
{
// The largest IR camera image, 320x240 at one byte per pixel
constexpr uint32_t MaxCameraDataSize = 320 * 240;
// Amiibo dumps are 540 bytes, some include a signature
constexpr uint32_t AmiiboReadSize = 1024;

NpadColor GetNpadColor(u32 color)
{
    return {
        .r = static_cast<u8>((color >> 16) & 0xFF),
        .g = static_cast<u8>((color >> 8) & 0xFF),
        .b = static_cast<u8>(color & 0xFF),
        .a = 0xff,
    };
}

NpadPowerInfo ToNpadPowerInfo(const InputPowerInfo & info)
{
    return {
        .is_powered = info.is_powered,
        .is_charging = info.is_charging,
        .battery_level = static_cast<NpadBatteryLevel>(info.battery_level),
    };
}

InputMifareRequest ToInputMifareRequest(const Common::Input::MifareRequest & request)
{
    static_assert(sizeof(Common::Input::MifareRequest) == sizeof(InputMifareRequest));
    InputMifareRequest result{};
    std::memcpy(&result, &request, sizeof(result));
    return result;
}
} // namespace

EmulatedController::EmulatedController(NpadIdType npad_id_type_, IInputController & input_) :
    input(input_),
    npad_id_type(npad_id_type_)
{
    input.RegisterCallback(OnInputEvent, this);
}

EmulatedController::~EmulatedController()
{
    input.UnregisterCallback(OnInputEvent, this);
}

NpadStyleIndex EmulatedController::MapSettingsTypeToNPad(ControllerType type)
{
    switch (type)
    {
    case ControllerType::ProController:
        return NpadStyleIndex::Fullkey;
    case ControllerType::DualJoyconDetached:
        return NpadStyleIndex::JoyconDual;
    case ControllerType::LeftJoycon:
        return NpadStyleIndex::JoyconLeft;
    case ControllerType::RightJoycon:
        return NpadStyleIndex::JoyconRight;
    case ControllerType::Handheld:
        return NpadStyleIndex::Handheld;
    case ControllerType::GameCube:
        return NpadStyleIndex::GameCube;
    case ControllerType::Pokeball:
        return NpadStyleIndex::Pokeball;
    case ControllerType::NES:
        return NpadStyleIndex::NES;
    case ControllerType::SNES:
        return NpadStyleIndex::SNES;
    case ControllerType::N64:
        return NpadStyleIndex::N64;
    case ControllerType::SegaGenesis:
        return NpadStyleIndex::SegaGenesis;
    default:
        return NpadStyleIndex::Fullkey;
    }
}

ControllerType EmulatedController::MapNPadToSettingsType(NpadStyleIndex type)
{
    switch (type)
    {
    case NpadStyleIndex::Fullkey:
        return ControllerType::ProController;
    case NpadStyleIndex::JoyconDual:
        return ControllerType::DualJoyconDetached;
    case NpadStyleIndex::JoyconLeft:
        return ControllerType::LeftJoycon;
    case NpadStyleIndex::JoyconRight:
        return ControllerType::RightJoycon;
    case NpadStyleIndex::Handheld:
        return ControllerType::Handheld;
    case NpadStyleIndex::GameCube:
        return ControllerType::GameCube;
    case NpadStyleIndex::Pokeball:
        return ControllerType::Pokeball;
    case NpadStyleIndex::NES:
        return ControllerType::NES;
    case NpadStyleIndex::SNES:
        return ControllerType::SNES;
    case NpadStyleIndex::N64:
        return ControllerType::N64;
    case NpadStyleIndex::SegaGenesis:
        return ControllerType::SegaGenesis;
    default:
        return ControllerType::ProController;
    }
}

void CALL EmulatedController::OnInputEvent(ControllerTriggerType type, void * user)
{
    static_cast<EmulatedController *>(user)->HandleInputEvent(type);
}

void EmulatedController::HandleInputEvent(ControllerTriggerType type)
{
    // A button press connects the first player, or handheld when it is the handheld type
    if (type == ControllerTriggerType::Button && !IsConnected())
    {
        const NpadStyleIndex current_type = GetNpadStyleIndex();
        if (npad_id_type == NpadIdType::Player1 && current_type != NpadStyleIndex::Handheld)
        {
            Connect();
        }
        if (npad_id_type == NpadIdType::Handheld && current_type == NpadStyleIndex::Handheld)
        {
            Connect();
        }
    }
    TriggerOnChange(type, true);
}

void EmulatedController::ApplySettings()
{
    InputPlayerConfig player{};
    input.GetPlayerConfig(player);

    {
        std::scoped_lock lock{mutex};
        settings_colors.fullkey = {
            .body = GetNpadColor(player.body_color_left),
            .button = GetNpadColor(player.button_color_left),
        };
        settings_colors.left = {
            .body = GetNpadColor(player.body_color_left),
            .button = GetNpadColor(player.button_color_left),
        };
        settings_colors.right = {
            .body = GetNpadColor(player.body_color_right),
            .button = GetNpadColor(player.button_color_right),
        };
    }

    // Other or debug controller should always be a pro controller
    if (npad_id_type != NpadIdType::Other)
    {
        SetNpadStyleIndex(MapSettingsTypeToNPad(player.controller_type));
    }
    else
    {
        SetNpadStyleIndex(NpadStyleIndex::Fullkey);
    }
    original_npad_type = npad_type;

    // Disable special features before disconnecting
    if (right_polling_mode != Common::Input::PollingMode::Active)
    {
        SetPollingMode(EmulatedDeviceIndex::RightIndex, Common::Input::PollingMode::Active);
    }

    Disconnect();
    if (player.connected)
    {
        Connect();
    }
}

void EmulatedController::ReloadFromSettings()
{
    input.ReloadFromSettings();
    ApplySettings();
}

void EmulatedController::SaveCurrentConfig()
{
    InputPlayerConfig player{};
    input.GetPlayerConfig(player);
    player.connected = IsConnected();
    player.controller_type = MapNPadToSettingsType(GetNpadStyleIndex());
    input.SetPlayerConfig(player);
    input.SaveCurrentConfig();
}

InputControllerState EmulatedController::InputState() const
{
    InputControllerState state{};
    input.GetState(state);
    return state;
}

HomeButtonState EmulatedController::GetHomeButtons() const
{
    HomeButtonState state{};
    state.home.Assign(InputState().home);
    return state;
}

CaptureButtonState EmulatedController::GetCaptureButtons() const
{
    CaptureButtonState state{};
    state.capture.Assign(InputState().capture);
    return state;
}

NpadButtonState EmulatedController::GetNpadButtons() const
{
    return ToNpadButtons(InputState());
}

NpadInputState EmulatedController::GetNpadInput() const
{
    const InputControllerState state = InputState();
    return {
        .buttons = ToNpadButtons(state),
        .sticks = ToSticks(state),
        .triggers = ToTriggers(state),
    };
}

NpadButtonState EmulatedController::ToNpadButtons(const InputControllerState & state) const
{
    NpadButtonState buttons{};
    buttons.raw = static_cast<NpadButton>(state.npad_buttons);

    // GC controllers have triggers not buttons
    if (GetNpadStyleIndex() == NpadStyleIndex::GameCube)
    {
        buttons.zl.Assign(state.left_trigger_pressed);
        buttons.zr.Assign(state.right_trigger_pressed);
    }
    return buttons;
}

DebugPadButton EmulatedController::GetDebugPadButtons() const
{
    DebugPadButton buttons{};
    buttons.raw = InputState().debug_pad_buttons;
    return buttons;
}

AnalogSticks EmulatedController::GetSticks() const
{
    return ToSticks(InputState());
}

AnalogSticks EmulatedController::ToSticks(const InputControllerState & state)
{
    return {
        .left = {.x = state.left_stick.x, .y = state.left_stick.y},
        .right = {.x = state.right_stick.x, .y = state.right_stick.y},
    };
}

NpadGcTriggerState EmulatedController::GetTriggers() const
{
    return ToTriggers(InputState());
}

NpadGcTriggerState EmulatedController::ToTriggers(const InputControllerState & state) const
{
    // Only GC controllers have analog triggers
    if (GetNpadStyleIndex() != NpadStyleIndex::GameCube)
    {
        return {};
    }
    NpadGcTriggerState triggers{};
    triggers.left = state.left_trigger;
    triggers.right = state.right_trigger;
    return triggers;
}

MotionState EmulatedController::GetMotions() const
{
    const InputControllerState state = InputState();
    MotionState motions{};
    static_assert(sizeof(motions.motion) == sizeof(state.motion));
    std::memcpy(motions.motion, state.motion, sizeof(motions.motion));
    return motions;
}

ControllerColors EmulatedController::GetColors() const
{
    const InputControllerState state = InputState();
    const bool fullkey = GetNpadStyleIndex() == NpadStyleIndex::Fullkey;

    std::scoped_lock lock{mutex};
    ControllerColors colors = settings_colors;

    // Colors reported by the devices replace the ones from settings
    for (std::size_t index = 0; index < 2; ++index)
    {
        const InputBodyColor & color = state.colors[index];
        if (color.body == 0)
        {
            continue;
        }
        colors.fullkey = {
            .body = GetNpadColor(color.body),
            .button = GetNpadColor(color.buttons),
        };
        if (fullkey)
        {
            colors.left = {
                .body = GetNpadColor(color.left_grip),
                .button = GetNpadColor(color.buttons),
            };
            colors.right = {
                .body = GetNpadColor(color.right_grip),
                .button = GetNpadColor(color.buttons),
            };
        }
        else if (index == LeftIndex)
        {
            colors.left = {
                .body = GetNpadColor(color.body),
                .button = GetNpadColor(color.buttons),
            };
        }
        else
        {
            colors.right = {
                .body = GetNpadColor(color.body),
                .button = GetNpadColor(color.buttons),
            };
        }
    }
    return colors;
}

BatteryLevelState EmulatedController::GetBattery() const
{
    const InputControllerState state = InputState();
    return {
        .dual = ToNpadPowerInfo(state.battery[DualIndex]),
        .left = ToNpadPowerInfo(state.battery[LeftIndex]),
        .right = ToNpadPowerInfo(state.battery[RightIndex]),
    };
}

const CameraState & EmulatedController::GetCamera() const
{
    std::scoped_lock lock{camera_mutex};
    camera_state.data.resize(MaxCameraDataSize);
    uint64_t sample = 0;
    InputCameraFormat format = InputCameraFormat::None;
    const uint32_t size = input.GetCameraData(sample, format, camera_state.data.data(), MaxCameraDataSize);
    camera_state.data.resize(std::min(size, MaxCameraDataSize));
    camera_state.sample = static_cast<std::size_t>(sample);
    camera_state.format = static_cast<Core::IrSensor::ImageTransferProcessorFormat>(format);
    return camera_state;
}

RingSensorForce EmulatedController::GetRingSensorForce() const
{
    return {.force = InputState().ring_force};
}

const NfcState & EmulatedController::GetNfc() const
{
    InputNfcStatus status{};
    input.GetNfcStatus(status);

    std::scoped_lock lock{mutex};
    nfc_state.state = static_cast<Common::Input::NfcState>(status.state);
    nfc_state.uuid_length = status.uuid_length;
    nfc_state.protocol = status.protocol;
    nfc_state.tag_type = status.tag_type;
    static_assert(sizeof(status.uuid) == sizeof(nfc_state.uuid));
    std::memcpy(nfc_state.uuid.data(), status.uuid, sizeof(status.uuid));
    return nfc_state;
}

bool EmulatedController::SetVibration(bool should_vibrate)
{
    VibrationValue vibration_value = DEFAULT_VIBRATION_VALUE;
    if (should_vibrate)
    {
        vibration_value.high_amplitude = 1.0f;
        vibration_value.low_amplitude = 1.0f;
    }

    return SetVibration(DeviceIndex::Left, vibration_value);
}

bool EmulatedController::SetVibration(u32 /*slot*/, Core::HID::VibrationGcErmCommand erm_command)
{
    VibrationValue vibration_value = DEFAULT_VIBRATION_VALUE;
    if (erm_command == Core::HID::VibrationGcErmCommand::Start)
    {
        vibration_value.high_amplitude = 1.0f;
        vibration_value.low_amplitude = 1.0f;
    }

    return SetVibration(DeviceIndex::Left, vibration_value);
}

bool EmulatedController::SetVibration(DeviceIndex device_index, const VibrationValue & vibration)
{
    if (device_index >= DeviceIndex::MaxDeviceIndex)
    {
        return false;
    }
    const std::size_t index = static_cast<std::size_t>(device_index);
    if (index < last_vibration_value.size())
    {
        last_vibration_value[index] = vibration;
    }
    const InputVibration input_vibration{
        .low_amplitude = vibration.low_amplitude,
        .low_frequency = vibration.low_frequency,
        .high_amplitude = vibration.high_amplitude,
        .high_frequency = vibration.high_frequency,
    };
    return input.SetVibration(static_cast<InputDeviceIndex>(index), input_vibration);
}

VibrationValue EmulatedController::GetActualVibrationValue(DeviceIndex device_index) const
{
    const std::size_t index = static_cast<std::size_t>(device_index);
    if (index >= last_vibration_value.size())
    {
        return Core::HID::DEFAULT_VIBRATION_VALUE;
    }
    return last_vibration_value[index];
}

bool EmulatedController::IsVibrationEnabled(std::size_t device_index)
{
    return input.IsVibrationEnabled(static_cast<InputDeviceIndex>(device_index));
}

Common::Input::DriverResult EmulatedController::SetPollingMode(EmulatedDeviceIndex device_index, Common::Input::PollingMode polling_mode)
{
    switch (device_index)
    {
    case EmulatedDeviceIndex::LeftIndex:
        left_polling_mode = polling_mode;
        break;
    case EmulatedDeviceIndex::RightIndex:
        right_polling_mode = polling_mode;
        break;
    default:
        left_polling_mode = polling_mode;
        right_polling_mode = polling_mode;
        break;
    }
    return static_cast<Common::Input::DriverResult>(input.SetPollingMode(static_cast<InputDeviceIndex>(device_index), static_cast<InputPollingMode>(polling_mode)));
}

Common::Input::PollingMode EmulatedController::GetPollingMode(EmulatedDeviceIndex device_index) const
{
    if (device_index == EmulatedDeviceIndex::LeftIndex)
    {
        return left_polling_mode;
    }
    return right_polling_mode;
}

bool EmulatedController::SetCameraFormat(Core::IrSensor::ImageTransferProcessorFormat camera_format)
{
    return input.SetCameraFormat(static_cast<InputCameraFormat>(camera_format));
}

bool EmulatedController::HasNfc() const
{
    switch (GetNpadStyleIndex())
    {
    case NpadStyleIndex::JoyconRight:
    case NpadStyleIndex::JoyconDual:
    case NpadStyleIndex::Fullkey:
    case NpadStyleIndex::Handheld:
        break;
    default:
        return false;
    }

    const bool has_virtual_nfc = npad_id_type == NpadIdType::Player1 || npad_id_type == NpadIdType::Handheld;
    const bool is_virtual_nfc_supported = input.SupportsNfc() != InputNfcState::NotSupported;
    return IsConnected() && (has_virtual_nfc && is_virtual_nfc_supported);
}

bool EmulatedController::AddNfcHandle()
{
    nfc_handles++;
    return SetPollingMode(EmulatedDeviceIndex::RightIndex, Common::Input::PollingMode::NFC) == Common::Input::DriverResult::Success;
}

bool EmulatedController::RemoveNfcHandle()
{
    nfc_handles--;
    if (nfc_handles <= 0)
    {
        return SetPollingMode(EmulatedDeviceIndex::RightIndex, Common::Input::PollingMode::Active) == Common::Input::DriverResult::Success;
    }
    return true;
}

bool EmulatedController::StartNfcPolling()
{
    return input.StartNfcPolling();
}

bool EmulatedController::StopNfcPolling()
{
    return input.StopNfcPolling();
}

bool EmulatedController::ReadAmiiboData(std::vector<u8> & data)
{
    data.resize(AmiiboReadSize);
    uint32_t read_size = 0;
    if (!input.ReadAmiiboData(data.data(), static_cast<uint32_t>(data.size()), read_size) && read_size > data.size())
    {
        // The tag is larger than the buffer, read it again with its size
        data.resize(read_size);
        if (!input.ReadAmiiboData(data.data(), static_cast<uint32_t>(data.size()), read_size))
        {
            data.clear();
            return false;
        }
    }
    if (read_size == 0 || read_size > data.size())
    {
        data.clear();
        return false;
    }
    data.resize(read_size);
    return true;
}

bool EmulatedController::WriteNfc(const std::vector<u8> & data)
{
    return input.WriteNfcData(data.data(), static_cast<uint32_t>(data.size()));
}

bool EmulatedController::ReadMifareData(const Common::Input::MifareRequest & request, Common::Input::MifareRequest & out_data)
{
    InputMifareRequest out_request{};
    if (!input.ReadMifareData(ToInputMifareRequest(request), out_request))
    {
        return false;
    }
    std::memcpy(&out_data, &out_request, sizeof(out_data));
    return true;
}

bool EmulatedController::WriteMifareData(const Common::Input::MifareRequest & request)
{
    return input.WriteMifareData(ToInputMifareRequest(request));
}

void EmulatedController::SetLedPattern()
{
    const LedPattern pattern = GetLedPattern();
    input.SetLedPattern(pattern.position1 != 0, pattern.position2 != 0, pattern.position3 != 0, pattern.position4 != 0);
}

void EmulatedController::SetGyroscopeZeroDriftMode(GyroscopeZeroDriftMode mode)
{
    input.SetGyroscopeZeroDriftMode(static_cast<InputGyroscopeZeroDriftMode>(mode));
}

void EmulatedController::SetSupportedNpadStyleTag(NpadStyleTag supported_styles)
{
    supported_style_tag = supported_styles;
    if (!is_connected)
    {
        return;
    }

    // Attempt to reconnect with the original type
    if (npad_type != original_npad_type)
    {
        Disconnect();
        const auto current_npad_type = npad_type;
        SetNpadStyleIndex(original_npad_type);
        if (IsControllerSupported())
        {
            Connect();
            return;
        }
        SetNpadStyleIndex(current_npad_type);
        Connect();
    }

    if (IsControllerSupported())
    {
        return;
    }

    Disconnect();

    // Fallback Fullkey controllers to Pro controllers
    if (IsControllerFullkey() && supported_style_tag.fullkey)
    {
        LOG_WARNING(Service_HID, "Reconnecting controller type {} as Pro controller", npad_type);
        SetNpadStyleIndex(NpadStyleIndex::Fullkey);
        Connect();
        return;
    }

    // Fallback Dual joycon controllers to Pro controllers
    if (npad_type == NpadStyleIndex::JoyconDual && supported_style_tag.fullkey)
    {
        LOG_WARNING(Service_HID, "Reconnecting controller type {} as Pro controller", npad_type);
        SetNpadStyleIndex(NpadStyleIndex::Fullkey);
        Connect();
        return;
    }

    // Fallback Pro controllers to Dual joycon
    if (npad_type == NpadStyleIndex::Fullkey && supported_style_tag.joycon_dual)
    {
        LOG_WARNING(Service_HID, "Reconnecting controller type {} as Dual Joycons", npad_type);
        SetNpadStyleIndex(NpadStyleIndex::JoyconDual);
        Connect();
        return;
    }

    LOG_ERROR(Service_HID, "Controller type {} is not supported. Disconnecting controller", npad_type);
}

bool EmulatedController::IsControllerFullkey() const
{
    switch (GetNpadStyleIndex())
    {
    case NpadStyleIndex::Fullkey:
    case NpadStyleIndex::GameCube:
    case NpadStyleIndex::NES:
    case NpadStyleIndex::SNES:
    case NpadStyleIndex::N64:
    case NpadStyleIndex::SegaGenesis:
        return true;
    default:
        return false;
    }
}

bool EmulatedController::IsControllerSupported() const
{
    switch (GetNpadStyleIndex())
    {
    case NpadStyleIndex::Fullkey:
        return supported_style_tag.fullkey.As<bool>();
    case NpadStyleIndex::Handheld:
        return supported_style_tag.handheld.As<bool>();
    case NpadStyleIndex::JoyconDual:
        return supported_style_tag.joycon_dual.As<bool>();
    case NpadStyleIndex::JoyconLeft:
        return supported_style_tag.joycon_left.As<bool>();
    case NpadStyleIndex::JoyconRight:
        return supported_style_tag.joycon_right.As<bool>();
    case NpadStyleIndex::GameCube:
        return supported_style_tag.gamecube.As<bool>();
    case NpadStyleIndex::Pokeball:
        return supported_style_tag.palma.As<bool>();
    case NpadStyleIndex::NES:
        return supported_style_tag.lark.As<bool>();
    case NpadStyleIndex::SNES:
        return supported_style_tag.lucia.As<bool>();
    case NpadStyleIndex::N64:
        return supported_style_tag.lagoon.As<bool>();
    case NpadStyleIndex::SegaGenesis:
        return supported_style_tag.lager.As<bool>();
    default:
        return false;
    }
}

void EmulatedController::Connect()
{
    if (!IsControllerSupported())
    {
        LOG_ERROR(Service_HID, "Controller type {} is not supported", GetNpadStyleIndex());
        return;
    }

    {
        std::scoped_lock lock{connect_mutex};
        if (is_connected)
        {
            return;
        }
        is_connected = true;
    }
    TriggerOnChange(ControllerTriggerType::Connected, true);
}

void EmulatedController::Disconnect()
{
    {
        std::scoped_lock lock{connect_mutex};
        if (!is_connected)
        {
            return;
        }
        is_connected = false;
    }
    TriggerOnChange(ControllerTriggerType::Disconnected, true);
}

bool EmulatedController::IsConnected() const
{
    std::scoped_lock lock{connect_mutex};
    return is_connected;
}

NpadIdType EmulatedController::GetNpadIdType() const
{
    return npad_id_type;
}

NpadStyleIndex EmulatedController::GetNpadStyleIndex() const
{
    std::scoped_lock lock{npad_mutex};
    return npad_type;
}

void EmulatedController::SetNpadStyleIndex(NpadStyleIndex npad_type_)
{
    {
        std::scoped_lock lock{npad_mutex};
        if (npad_type == npad_type_)
        {
            return;
        }
        if (IsConnected())
        {
            LOG_WARNING(Service_HID, "Controller {} type changed while it's connected", Service::HID::NpadIdTypeToIndex(npad_id_type));
        }
        npad_type = npad_type_;
    }
    TriggerOnChange(ControllerTriggerType::Type, true);
}

LedPattern EmulatedController::GetLedPattern() const
{
    switch (npad_id_type)
    {
    case NpadIdType::Player1:
        return LedPattern{1, 0, 0, 0};
    case NpadIdType::Player2:
        return LedPattern{1, 1, 0, 0};
    case NpadIdType::Player3:
        return LedPattern{1, 1, 1, 0};
    case NpadIdType::Player4:
        return LedPattern{1, 1, 1, 1};
    case NpadIdType::Player5:
        return LedPattern{1, 0, 0, 1};
    case NpadIdType::Player6:
        return LedPattern{1, 0, 1, 0};
    case NpadIdType::Player7:
        return LedPattern{1, 0, 1, 1};
    case NpadIdType::Player8:
        return LedPattern{0, 1, 1, 0};
    default:
        return LedPattern{0, 0, 0, 0};
    }
}

void EmulatedController::TriggerOnChange(ControllerTriggerType type, bool is_npad_service_update)
{
    std::scoped_lock lock{callback_mutex};
    for (const auto & poller_pair : callback_list)
    {
        const ControllerUpdateCallback & poller = poller_pair.second;
        if (!is_npad_service_update && poller.is_npad_service)
        {
            continue;
        }
        if (poller.on_change)
        {
            poller.on_change(type);
        }
    }
}

int EmulatedController::SetCallback(ControllerUpdateCallback update_callback)
{
    std::scoped_lock lock{callback_mutex};
    callback_list.insert_or_assign(last_callback_key, std::move(update_callback));
    return last_callback_key++;
}

void EmulatedController::DeleteCallback(int key)
{
    std::scoped_lock lock{callback_mutex};
    const auto & iterator = callback_list.find(key);
    if (iterator == callback_list.end())
    {
        LOG_ERROR(Input, "Tried to delete non-existent callback {}", key);
        return;
    }
    callback_list.erase(iterator);
}

void EmulatedController::StatusUpdate()
{
    input.StatusUpdate();
}

} // namespace Core::HID
