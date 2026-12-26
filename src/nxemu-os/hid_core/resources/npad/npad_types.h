// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "hid_core/hid_types.h"

namespace Core::HID {
class EmulatedController;
}

namespace Service::HID {
static constexpr std::size_t MaxSupportedNpadIdTypes = 10;
static constexpr std::size_t StyleIndexCount = 7;

// This is nn::hid::NpadJoyHoldType
enum class NpadJoyHoldType : uint64_t {
    Vertical = 0,
    Horizontal = 1,
};

// This is nn::hid::NpadJoyAssignmentMode
enum class NpadJoyAssignmentMode : uint32_t {
    Dual = 0,
    Single = 1,
};

// This is nn::hid::NpadJoyDeviceType
enum class NpadJoyDeviceType : int64_t {
    Left = 0,
    Right = 1,
};

// This is nn::hid::NpadHandheldActivationMode
enum class NpadHandheldActivationMode : uint64_t {
    Dual = 0,
    Single = 1,
    None = 2,
    MaxActivationMode = 3,
};

// This is nn::hid::system::AppletFooterUiAttributesSet
struct AppletFooterUiAttributes {
    INSERT_PADDING_BYTES(0x4);
};

// This is nn::hid::system::AppletFooterUiType
enum class AppletFooterUiType : uint8_t {
    None = 0,
    HandheldNone = 1,
    HandheldJoyConLeftOnly = 2,
    HandheldJoyConRightOnly = 3,
    HandheldJoyConLeftJoyConRight = 4,
    JoyDual = 5,
    JoyDualLeftOnly = 6,
    JoyDualRightOnly = 7,
    JoyLeftHorizontal = 8,
    JoyLeftVertical = 9,
    JoyRightHorizontal = 10,
    JoyRightVertical = 11,
    SwitchProController = 12,
    CompatibleProController = 13,
    CompatibleJoyCon = 14,
    LarkHvc1 = 15,
    LarkHvc2 = 16,
    LarkNesLeft = 17,
    LarkNesRight = 18,
    Lucia = 19,
    Verification = 20,
    Lagon = 21,
};

using AppletFooterUiVariant = uint8_t;

// This is "nn::hid::system::AppletDetailedUiType".
struct AppletDetailedUiType {
    AppletFooterUiVariant ui_variant;
    INSERT_PADDING_BYTES(0x2);
    AppletFooterUiType footer;
};
static_assert(sizeof(AppletDetailedUiType) == 0x4, "AppletDetailedUiType is an invalid size");
// This is nn::hid::NpadCommunicationMode
enum class NpadCommunicationMode : uint64_t {
    Mode_5ms = 0,
    Mode_10ms = 1,
    Mode_15ms = 2,
    Default = 3,
};

enum class NpadRevision : uint32_t {
    Revision0 = 0,
    Revision1 = 1,
    Revision2 = 2,
    Revision3 = 3,
    Revision5 = 5,
};

// This is nn::hid::detail::ColorAttribute
enum class ColorAttribute : uint32_t {
    Ok = 0,
    ReadError = 1,
    NoController = 2,
};
static_assert(sizeof(ColorAttribute) == 4, "ColorAttribute is an invalid size");

// This is nn::hid::detail::NpadFullKeyColorState
struct NpadFullKeyColorState {
    ColorAttribute attribute{ColorAttribute::NoController};
    Core::HID::NpadControllerColor fullkey{};
};
static_assert(sizeof(NpadFullKeyColorState) == 0xC, "NpadFullKeyColorState is an invalid size");

// This is nn::hid::detail::NpadJoyColorState
struct NpadJoyColorState {
    ColorAttribute attribute{ColorAttribute::NoController};
    Core::HID::NpadControllerColor left{};
    Core::HID::NpadControllerColor right{};
};
static_assert(sizeof(NpadJoyColorState) == 0x14, "NpadJoyColorState is an invalid size");

// This is nn::hid::NpadAttribute
struct NpadAttribute {
    union {
        uint32_t raw{};
        BitField<0, 1, uint32_t> is_connected;
        BitField<1, 1, uint32_t> is_wired;
        BitField<2, 1, uint32_t> is_left_connected;
        BitField<3, 1, uint32_t> is_left_wired;
        BitField<4, 1, uint32_t> is_right_connected;
        BitField<5, 1, uint32_t> is_right_wired;
    };
};
static_assert(sizeof(NpadAttribute) == 4, "NpadAttribute is an invalid size");

// This is nn::hid::NpadFullKeyState
// This is nn::hid::NpadHandheldState
// This is nn::hid::NpadJoyDualState
// This is nn::hid::NpadJoyLeftState
// This is nn::hid::NpadJoyRightState
// This is nn::hid::NpadPalmaState
// This is nn::hid::NpadSystemExtState
struct NPadGenericState {
    s64_le sampling_number{};
    Core::HID::NpadButtonState npad_buttons{};
    Core::HID::AnalogStickState l_stick{};
    Core::HID::AnalogStickState r_stick{};
    NpadAttribute connection_status{};
    INSERT_PADDING_BYTES(4); // Reserved
};
static_assert(sizeof(NPadGenericState) == 0x28, "NPadGenericState is an invalid size");

// This is nn::hid::server::NpadGcTriggerState
struct NpadGcTriggerState {
    int64_t sampling_number{};
    int32_t l_analog{};
    int32_t r_analog{};
};
static_assert(sizeof(NpadGcTriggerState) == 0x10, "NpadGcTriggerState is an invalid size");

// This is nn::hid::NpadCondition (global controller condition structure)
struct NpadCondition {
    uint32_t _00{};
    uint32_t is_initialized{1};
    uint32_t hold_type{static_cast<uint32_t>(NpadJoyHoldType::Horizontal)};
    uint32_t is_valid{1};
};
static_assert(sizeof(NpadCondition) == 0x10, "NpadCondition is an invalid size");

// This is nn::hid::NpadSystemProperties
struct NPadSystemProperties {
    union {
        int64_t raw{};
        BitField<0, 1, int64_t> is_charging_joy_dual;
        BitField<1, 1, int64_t> is_charging_joy_left;
        BitField<2, 1, int64_t> is_charging_joy_right;
        BitField<3, 1, int64_t> is_powered_joy_dual;
        BitField<4, 1, int64_t> is_powered_joy_left;
        BitField<5, 1, int64_t> is_powered_joy_right;
        BitField<9, 1, int64_t> is_system_unsupported_button;
        BitField<10, 1, int64_t> is_system_ext_unsupported_button;
        BitField<11, 1, int64_t> is_vertical;
        BitField<12, 1, int64_t> is_horizontal;
        BitField<13, 1, int64_t> use_plus;
        BitField<14, 1, int64_t> use_minus;
        BitField<15, 1, int64_t> use_directional_buttons;
    };
};
static_assert(sizeof(NPadSystemProperties) == 0x8, "NPadSystemProperties is an invalid size");

// This is nn::hid::NpadSystemButtonProperties
struct NpadSystemButtonProperties {
    union {
        int32_t raw{};
        BitField<0, 1, int32_t> is_home_button_protection_enabled;
    };
};
static_assert(sizeof(NpadSystemButtonProperties) == 0x4, "NPadButtonProperties is an invalid size");

// This is nn::hid::system::DeviceType
struct DeviceType {
    union {
        uint32_t raw{};
        BitField<0, 1, int32_t> fullkey;
        BitField<1, 1, int32_t> debug_pad;
        BitField<2, 1, int32_t> handheld_left;
        BitField<3, 1, int32_t> handheld_right;
        BitField<4, 1, int32_t> joycon_left;
        BitField<5, 1, int32_t> joycon_right;
        BitField<6, 1, int32_t> palma;
        BitField<7, 1, int32_t> lark_hvc_left;
        BitField<8, 1, int32_t> lark_hvc_right;
        BitField<9, 1, int32_t> lark_nes_left;
        BitField<10, 1, int32_t> lark_nes_right;
        BitField<11, 1, int32_t> handheld_lark_hvc_left;
        BitField<12, 1, int32_t> handheld_lark_hvc_right;
        BitField<13, 1, int32_t> handheld_lark_nes_left;
        BitField<14, 1, int32_t> handheld_lark_nes_right;
        BitField<15, 1, int32_t> lucia;
        BitField<16, 1, int32_t> lagon;
        BitField<17, 1, int32_t> lager;
        BitField<31, 1, int32_t> system;
    };
};

// This is nn::hid::detail::NfcXcdDeviceHandleStateImpl
struct NfcXcdDeviceHandleStateImpl {
    uint64_t handle{};
    bool is_available{};
    bool is_activated{};
    INSERT_PADDING_BYTES(0x6); // Reserved
    uint64_t sampling_number{};
};
static_assert(sizeof(NfcXcdDeviceHandleStateImpl) == 0x18,
              "NfcXcdDeviceHandleStateImpl is an invalid size");

// This is nn::hid::NpadLarkType
enum class NpadLarkType : uint32_t {
    Invalid,
    H1,
    H2,
    NL,
    NR,
};

// This is nn::hid::NpadLuciaType
enum class NpadLuciaType : uint32_t {
    Invalid,
    J,
    E,
    U,
};

// This is nn::hid::NpadLagonType
enum class NpadLagonType : uint32_t {
    Invalid,
};

// This is nn::hid::NpadLagerType
enum class NpadLagerType : uint32_t {
    Invalid,
    J,
    E,
    U,
};

// nn::hidtypes::FeatureType
struct FeatureType {
    union {
        uint64_t raw{};
        BitField<0, 1, uint64_t> has_left_analog_stick;
        BitField<1, 1, uint64_t> has_right_analog_stick;
        BitField<2, 1, uint64_t> has_left_joy_six_axis_sensor;
        BitField<3, 1, uint64_t> has_right_joy_six_axis_sensor;
        BitField<4, 1, uint64_t> has_fullkey_joy_six_axis_sensor;
        BitField<5, 1, uint64_t> has_left_lra_vibration_device;
        BitField<6, 1, uint64_t> has_right_lra_vibration_device;
        BitField<7, 1, uint64_t> has_gc_vibration_device;
        BitField<8, 1, uint64_t> has_erm_vibration_device;
        BitField<9, 1, uint64_t> has_left_joy_rail_bus;
        BitField<10, 1, uint64_t> has_right_joy_rail_bus;
        BitField<11, 1, uint64_t> has_internal_bus;
        BitField<12, 1, uint64_t> is_palma;
        BitField<13, 1, uint64_t> has_nfc;
        BitField<14, 1, uint64_t> has_ir_sensor;
        BitField<15, 1, uint64_t> is_analog_stick_calibration_supported;
        BitField<16, 1, uint64_t> is_six_axis_Sensor_user_calibration_supported;
        BitField<17, 1, uint64_t> has_left_right_joy_battery;
        BitField<18, 1, uint64_t> has_fullkey_battery;
        BitField<19, 1, uint64_t> is_disconnect_controller_if_battery_none;
        BitField<20, 1, uint64_t> has_controller_color;
        BitField<21, 1, uint64_t> has_grip_color;
        BitField<22, 1, uint64_t> has_identification_code;
        BitField<23, 1, uint64_t> has_bluetooth_address;
        BitField<24, 1, uint64_t> has_mcu;
        BitField<25, 1, uint64_t> has_notification_led;
        BitField<26, 1, uint64_t> has_directional_buttons;
        BitField<27, 1, uint64_t> has_indicator_led;
        BitField<28, 1, uint64_t> is_button_config_embedded_supported;
        BitField<29, 1, uint64_t> is_button_config_full_supported;
        BitField<30, 1, uint64_t> is_button_config_left_supported;
        BitField<31, 1, uint64_t> is_button_config_right_supported;
        BitField<32, 1, uint64_t> is_usb_hid_device;
        BitField<33, 1, uint64_t> is_kuina_device;
        BitField<34, 1, uint64_t> is_direct_usb_to_bt_switching_device;
        BitField<35, 1, uint64_t> is_normalize_analog_stick_with_inner_cross;
    };
};
static_assert(sizeof(FeatureType) == 8, "FeatureType is an invalid size");

// This is nn::hid::AssignmentStyle
struct AssignmentStyle {
    union {
        uint32_t raw{};
        BitField<0, 1, uint32_t> is_external_assigned;
        BitField<1, 1, uint32_t> is_external_left_assigned;
        BitField<2, 1, uint32_t> is_external_right_assigned;
        BitField<3, 1, uint32_t> is_handheld_assigned;
        BitField<4, 1, uint32_t> is_handheld_left_assigned;
        BitField<5, 1, uint32_t> is_handheld_right_assigned;
    };
};
static_assert(sizeof(AssignmentStyle) == 4, "AssignmentStyle is an invalid size");

// This is nn::hid::server::IAbstractedPad::InternalFlags
struct InternalFlags {
    union {
        uint32_t raw{};
        BitField<0, 1, uint32_t> is_bound;
        BitField<1, 1, uint32_t> is_connected;
        BitField<2, 1, uint32_t> is_battery_low_ovln_required;
        BitField<3, 1, uint32_t> is_battery_low_ovln_delay_required;
        BitField<4, 1, uint32_t> is_sample_received;
        BitField<5, 1, uint32_t> is_virtual_input;
        BitField<6, 1, uint32_t> is_wired;
        BitField<8, 1, uint32_t> use_center_clamp;
        BitField<9, 1, uint32_t> has_virtual_six_axis_sensor_acceleration;
        BitField<10, 1, uint32_t> has_virtual_six_axis_sensor_angle;
        BitField<11, 1, uint32_t> is_debug_pad;
    };
};
static_assert(sizeof(InternalFlags) == 4, "InternalFlags is an invalid size");

/// This is nn::hid::server::IAbstractedPad
struct IAbstractedPad {
    InternalFlags internal_flags;
    uint64_t controller_id;
    uint32_t controller_number;
    uint64_t low_battery_display_delay_time;
    uint64_t low_battery_display_delay_interval;
    FeatureType feature_set;
    FeatureType disabled_feature_set;
    AssignmentStyle assignment_style;
    NpadStyleIndex device_type;
    Core::HID::NpadInterfaceType interface_type;
    Core::HID::NpadPowerInfo power_info;
    uint32_t pad_state;
    uint32_t button_mask;
    uint32_t system_button_mask;
    uint8_t indicator;
    std::vector<float> virtual_six_axis_sensor_acceleration;
    std::vector<float> virtual_six_axis_sensor_angle;
    Core::HID::EmulatedController* xcd_handle;
    uint64_t color;
};
} // namespace Service::HID
