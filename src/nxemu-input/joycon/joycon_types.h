// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Based on dkms-hid-nintendo implementation, CTCaer joycon toolkit and dekuNukem reverse
// engineering https://github.com/nicman23/dkms-hid-nintendo/blob/master/src/hid-nintendo.c
// https://github.com/CTCaer/jc_toolkit
// https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#pragma once

#include <SDL3/SDL_hidapi.h>
#include <array>
#include <functional>

#include "common/bit_field.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>

constexpr uint32_t JOYCON_MAX_ERROR_COUNT = 50;
constexpr uint32_t JOYCON_MAX_BUFFER_SIZE = 368;
constexpr std::array<uint8_t, 8> JOYCON_DEFAULT_VIBRATION_BUFFER{0x0, 0x1, 0x40, 0x40, 0x0, 0x1, 0x40, 0x40};

using Joycon_MacAddress = std::array<uint8_t, 6>;
using Joycon_SerialNumber = std::array<uint8_t, 15>;
using Joycon_TagUUID = std::array<uint8_t, 7>;
using Joycon_MifareUUID = std::array<uint8_t, 4>;

enum class Joycon_ControllerType : uint8_t
{
    None = 0x00,
    Left = 0x01,
    Right = 0x02,
    Pro = 0x03,
    Dual = 0x05, // TODO: Verify this id
    LarkHvc1 = 0x07,
    LarkHvc2 = 0x08,
    LarkNesLeft = 0x09,
    LarkNesRight = 0x0A,
    Lucia = 0x0B,
    Lagon = 0x0C,
    Lager = 0x0D,
};

enum class Joycon_PadAxes
{
    LeftStickX,
    LeftStickY,
    RightStickX,
    RightStickY,
    Undefined,
};

enum class Joycon_PadMotion
{
    LeftMotion,
    RightMotion,
    Undefined,
};

enum class Joycon_PadButton : uint32_t
{
    Down = 0x000001,
    Up = 0x000002,
    Right = 0x000004,
    Left = 0x000008,
    LeftSR = 0x000010,
    LeftSL = 0x000020,
    L = 0x000040,
    ZL = 0x000080,
    Y = 0x000100,
    X = 0x000200,
    B = 0x000400,
    A = 0x000800,
    RightSR = 0x001000,
    RightSL = 0x002000,
    R = 0x004000,
    ZR = 0x008000,
    Minus = 0x010000,
    Plus = 0x020000,
    StickR = 0x040000,
    StickL = 0x080000,
    Home = 0x100000,
    Capture = 0x200000,
};

enum class Joycon_PassivePadButton : uint32_t
{
    Down_A = 0x0001,
    Right_X = 0x0002,
    Left_B = 0x0004,
    Up_Y = 0x0008,
    SL = 0x0010,
    SR = 0x0020,
    Minus = 0x0100,
    Plus = 0x0200,
    StickL = 0x0400,
    StickR = 0x0800,
    Home = 0x1000,
    Capture = 0x2000,
    L_R = 0x4000,
    ZL_ZR = 0x8000,
};

enum class Joycon_PassivePadStick : uint8_t
{
    Right = 0x00,
    RightDown = 0x01,
    Down = 0x02,
    DownLeft = 0x03,
    Left = 0x04,
    LeftUp = 0x05,
    Up = 0x06,
    UpRight = 0x07,
    Neutral = 0x08,
};

enum class Joycon_OutputReport : uint8_t
{
    RUMBLE_AND_SUBCMD = 0x01,
    FW_UPDATE_PKT = 0x03,
    RUMBLE_ONLY = 0x10,
    MCU_DATA = 0x11,
    USB_CMD = 0x80,
};

enum class Joycon_FeatureReport : uint8_t
{
    Last_SUBCMD = 0x02,
    OTA_GW_UPGRADE = 0x70,
    SETUP_MEM_READ = 0x71,
    MEM_READ = 0x72,
    ERASE_MEM_SECTOR = 0x73,
    MEM_WRITE = 0x74,
    LAUNCH = 0x75,
};

enum class Joycon_SubCommand : uint8_t
{
    STATE = 0x00,
    MANUAL_BT_PAIRING = 0x01,
    REQ_DEV_INFO = 0x02,
    SET_REPORT_MODE = 0x03,
    TRIGGERS_ELAPSED = 0x04,
    GET_PAGE_LIST_STATE = 0x05,
    SET_HCI_STATE = 0x06,
    RESET_PAIRING_INFO = 0x07,
    LOW_POWER_MODE = 0x08,
    SPI_FLASH_READ = 0x10,
    SPI_FLASH_WRITE = 0x11,
    SPI_SECTOR_ERASE = 0x12,
    RESET_MCU = 0x20,
    SET_MCU_CONFIG = 0x21,
    SET_MCU_STATE = 0x22,
    SET_PLAYER_LIGHTS = 0x30,
    GET_PLAYER_LIGHTS = 0x31,
    SET_HOME_LIGHT = 0x38,
    ENABLE_IMU = 0x40,
    SET_IMU_SENSITIVITY = 0x41,
    WRITE_IMU_REG = 0x42,
    READ_IMU_REG = 0x43,
    ENABLE_VIBRATION = 0x48,
    GET_REGULATED_VOLTAGE = 0x50,
    SET_EXTERNAL_CONFIG = 0x58,
    GET_EXTERNAL_DEVICE_INFO = 0x59,
    ENABLE_EXTERNAL_POLLING = 0x5A,
    DISABLE_EXTERNAL_POLLING = 0x5B,
    SET_EXTERNAL_FORMAT_CONFIG = 0x5C,
};

enum class Joycon_UsbSubCommand : uint8_t
{
    CONN_STATUS = 0x01,
    HADSHAKE = 0x02,
    BAUDRATE_3M = 0x03,
    NO_TIMEOUT = 0x04,
    EN_TIMEOUT = 0x05,
    RESET = 0x06,
    PRE_HANDSHAKE = 0x91,
    SEND_UART = 0x92,
};

enum class Joycon_CalibrationMagic : uint8_t
{
    USR_MAGIC_0 = 0xB2,
    USR_MAGIC_1 = 0xA1,
};

enum class Joycon_SpiAddress : uint16_t
{
    MAGIC = 0x0000,
    MAC_ADDRESS = 0x0015,
    PAIRING_INFO = 0x2000,
    SHIPMENT = 0x5000,
    SERIAL_NUMBER = 0x6000,
    DEVICE_TYPE = 0x6012,
    FORMAT_VERSION = 0x601B,
    FACT_IMU_DATA = 0x6020,
    FACT_LEFT_DATA = 0x603d,
    FACT_RIGHT_DATA = 0x6046,
    COLOR_DATA = 0x6050,
    DESIGN_VARIATION = 0x605C,
    SENSOR_DATA = 0x6080,
    USER_LEFT_MAGIC = 0x8010,
    USER_LEFT_DATA = 0x8012,
    USER_RIGHT_MAGIC = 0x801B,
    USER_RIGHT_DATA = 0x801D,
    USER_IMU_MAGIC = 0x8026,
    USER_IMU_DATA = 0x8028,
};

enum class Joycon_ReportMode : uint8_t
{
    ACTIVE_POLLING_NFC_IR_CAMERA_DATA = 0x00,
    ACTIVE_POLLING_NFC_IR_CAMERA_CONFIGURATION = 0x01,
    ACTIVE_POLLING_NFC_IR_CAMERA_DATA_CONFIGURATION = 0x02,
    ACTIVE_POLLING_IR_CAMERA_DATA = 0x03,
    SUBCMD_REPLY = 0x21,
    MCU_UPDATE_STATE = 0x23,
    STANDARD_FULL_60HZ = 0x30,
    NFC_IR_MODE_60HZ = 0x31,
    SIMPLE_HID_MODE = 0x3F,
    INPUT_USB_RESPONSE = 0x81,
};

enum class Joycon_GyroSensitivity : uint8_t
{
    DPS250,
    DPS500,
    DPS1000,
    DPS2000, // Default
};

enum class Joycon_AccelerometerSensitivity : uint8_t
{
    G8, // Default
    G4,
    G2,
    G16,
};

enum class Joycon_GyroPerformance : uint8_t
{
    HZ833,
    HZ208, // Default
};

enum class Joycon_AccelerometerPerformance : uint8_t
{
    HZ200,
    HZ100, // Default
};

enum class Joycon_MCUCommand : uint8_t
{
    ConfigureMCU = 0x21,
    ConfigureIR = 0x23,
};

enum class Joycon_MCUSubCommand : uint8_t
{
    SetMCUMode = 0x0,
    SetDeviceMode = 0x1,
    ReadDeviceMode = 0x02,
    WriteDeviceRegisters = 0x4,
};

enum class Joycon_MCUMode : uint8_t
{
    Suspend = 0,
    Standby = 1,
    Ringcon = 3,
    NFC = 4,
    IR = 5,
    MaybeFWUpdate = 6,
};

enum class Joycon_MCURequest : uint8_t
{
    GetMCUStatus = 1,
    GetNFCData = 2,
    GetIRData = 3,
};

enum class Joycon_MCUReport : uint8_t
{
    Empty = 0x00,
    StateReport = 0x01,
    IRData = 0x03,
    BusyInitializing = 0x0b,
    IRStatus = 0x13,
    IRRegisters = 0x1b,
    NFCState = 0x2a,
    NFCReadData = 0x3a,
    EmptyAwaitingCmd = 0xff,
};

enum class Joycon_MCUPacketFlag : uint8_t
{
    MorePacketsRemaining = 0x00,
    LastCommandPacket = 0x08,
};

enum class Joycon_NFCCommand : uint8_t
{
    CancelAll = 0x00,
    StartPolling = 0x01,
    StopPolling = 0x02,
    StartWaitingReceive = 0x04,
    ReadNtag = 0x06,
    WriteNtag = 0x08,
    Mifare = 0x0F,
};

enum class Joycon_NFCTagType : uint8_t
{
    AllTags = 0x00,
    Ntag215 = 0x01,
};

enum class Joycon_NFCPages
{
    Block0 = 0,
    Block3 = 3,
    Block45 = 45,
    Block135 = 135,
    Block231 = 231,
};

enum class Joycon_NFCStatus : uint8_t
{
    Ready = 0x00,
    Polling = 0x01,
    LastPackage = 0x04,
    WriteDone = 0x05,
    TagLost = 0x07,
    WriteReady = 0x09,
    MifareDone = 0x10,
};

enum class Joycon_MifareCmd : uint8_t
{
    None = 0x00,
    Read = 0x30,
    AuthA = 0x60,
    AuthB = 0x61,
    Write = 0xA0,
    Transfer = 0xB0,
    Decrement = 0xC0,
    Increment = 0xC1,
    Store = 0xC2
};

enum class Joycon_IrsMode : uint8_t
{
    None = 0x02,
    Moment = 0x03,
    Dpd = 0x04,
    Clustering = 0x06,
    ImageTransfer = 0x07,
    Silhouette = 0x08,
    TeraImage = 0x09,
    SilhouetteTeraImage = 0x0A,
};

enum class Joycon_IrsResolution
{
    Size320x240,
    Size160x120,
    Size80x60,
    Size40x30,
    Size20x15,
    None,
};

enum class Joycon_IrsResolutionCode : uint8_t
{
    Size320x240 = 0x00, // Full pixel array
    Size160x120 = 0x50, // Sensor Binning [2 X 2]
    Size80x60 = 0x64,   // Sensor Binning [4 x 2] and Skipping [1 x 2]
    Size40x30 = 0x69,   // Sensor Binning [4 x 2] and Skipping [2 x 4]
    Size20x15 = 0x6A,   // Sensor Binning [4 x 2] and Skipping [4 x 4]
};

// Size of image divided by 300
enum class Joycon_IrsFragments : uint8_t
{
    Size20x15 = 0x00,
    Size40x30 = 0x03,
    Size80x60 = 0x0f,
    Size160x120 = 0x3f,
    Size320x240 = 0xFF,
};

enum class Joycon_IrLeds : uint8_t
{
    BrightAndDim = 0x00,
    Bright = 0x20,
    Dim = 0x10,
    None = 0x30,
};

enum class Joycon_IrExLedFilter : uint8_t
{
    Disabled = 0x00,
    Enabled = 0x03,
};

enum class Joycon_IrImageFlip : uint8_t
{
    Normal = 0x00,
    Inverted = 0x02,
};

enum class Joycon_IrRegistersAddress : uint16_t
{
    UpdateTime = 0x0400,
    FinalizeConfig = 0x0700,
    LedFilter = 0x0e00,
    Leds = 0x1000,
    LedIntensityMSB = 0x1100,
    LedIntensityLSB = 0x1200,
    ImageFlip = 0x2d00,
    Resolution = 0x2e00,
    DigitalGainLSB = 0x2e01,
    DigitalGainMSB = 0x2f01,
    ExposureLSB = 0x3001,
    ExposureMSB = 0x3101,
    ExposureTime = 0x3201,
    WhitePixelThreshold = 0x4301,
    DenoiseSmoothing = 0x6701,
    DenoiseEdge = 0x6801,
    DenoiseColor = 0x6901,
};

enum class Joycon_ExternalDeviceId : uint16_t
{
    RingController = 0x2000,
    Starlink = 0x2800,
};

struct Joycon_MotionSensorCalibration
{
    int16_t offset;
    int16_t scale;
};

struct Joycon_MotionCalibration
{
    std::array<Joycon_MotionSensorCalibration, 3> accelerometer;
    std::array<Joycon_MotionSensorCalibration, 3> gyro;
};

struct Joycon_MotionData
{
    float gyro_x{};
    float gyro_y{};
    float gyro_z{};
    float accel_x{};
    float accel_y{};
    float accel_z{};
    // Microseconds since the last sample
    uint64_t delta_timestamp{};
};

struct Joycon_MagicSpiCalibration
{
    Joycon_CalibrationMagic first;
    Joycon_CalibrationMagic second;
};
static_assert(sizeof(Joycon_MagicSpiCalibration) == 0x2, "Joycon_MagicSpiCalibration is an invalid size");

struct Joycon_LeftStickSpiCalibration
{
    std::array<uint8_t, 3> max;
    std::array<uint8_t, 3> center;
    std::array<uint8_t, 3> min;
};
static_assert(sizeof(Joycon_LeftStickSpiCalibration) == 0x9, "Joycon_LeftStickSpiCalibration is an invalid size");

struct Joycon_RightStickSpiCalibration
{
    std::array<uint8_t, 3> center;
    std::array<uint8_t, 3> min;
    std::array<uint8_t, 3> max;
};
static_assert(sizeof(Joycon_RightStickSpiCalibration) == 0x9, "Joycon_RightStickSpiCalibration is an invalid size");

struct Joycon_StickAxisCalibration
{
    uint16_t max;
    uint16_t min;
    uint16_t center;
};

struct Joycon_StickCalibration
{
    Joycon_StickAxisCalibration x;
    Joycon_StickAxisCalibration y;
};

struct Joycon_ImuSpiCalibration
{
    std::array<int16_t, 3> accelerometer_offset;
    std::array<int16_t, 3> accelerometer_scale;
    std::array<int16_t, 3> gyroscope_offset;
    std::array<int16_t, 3> gyroscope_scale;
};
static_assert(sizeof(Joycon_ImuSpiCalibration) == 0x18, "Joycon_ImuSpiCalibration is an invalid size");

struct Joycon_RingCalibration
{
    int16_t default_value;
    int16_t max_value;
    int16_t min_value;
};

struct Joycon_Color
{
    uint32_t body;
    uint32_t buttons;
    uint32_t left_grip;
    uint32_t right_grip;
};

struct Joycon_Battery
{
    union
    {
        uint8_t raw{};

        BitField<0, 4, uint8_t> unknown;
        BitField<4, 1, uint8_t> charging;
        BitField<5, 3, uint8_t> status;
    };
};

struct Joycon_VibrationValue
{
    float low_amplitude;
    float low_frequency;
    float high_amplitude;
    float high_frequency;
};

struct JoyconHandle
{
    SDL_hid_device * handle = nullptr;
    uint8_t packet_counter{};
};

struct Joycon_MCUConfig
{
    Joycon_MCUCommand command;
    Joycon_MCUSubCommand sub_command;
    Joycon_MCUMode mode;
    INSERT_PADDING_BYTES(0x22);
    uint8_t crc;
};
static_assert(sizeof(Joycon_MCUConfig) == 0x26, "Joycon_MCUConfig is an invalid size");

#pragma pack(push, 1)
struct Joycon_InputReportPassive
{
    Joycon_ReportMode report_mode;
    uint16_t button_input;
    uint8_t stick_state;
    std::array<uint8_t, 10> unknown_data;
};
static_assert(sizeof(Joycon_InputReportPassive) == 0xE, "Joycon_InputReportPassive is an invalid size");

struct Joycon_InputReportActive
{
    Joycon_ReportMode report_mode;
    uint8_t packet_id;
    Joycon_Battery battery_status;
    std::array<uint8_t, 3> button_input;
    std::array<uint8_t, 3> left_stick_state;
    std::array<uint8_t, 3> right_stick_state;
    uint8_t vibration_code;
    std::array<int16_t, 6 * 2> motion_input;
    INSERT_PADDING_BYTES(0x2);
    int16_t ring_input;
};
static_assert(sizeof(Joycon_InputReportActive) == 0x29, "Joycon_InputReportActive is an invalid size");

struct Joycon_InputReportNfcIr
{
    Joycon_ReportMode report_mode;
    uint8_t packet_id;
    Joycon_Battery battery_status;
    std::array<uint8_t, 3> button_input;
    std::array<uint8_t, 3> left_stick_state;
    std::array<uint8_t, 3> right_stick_state;
    uint8_t vibration_code;
    std::array<int16_t, 6 * 2> motion_input;
    INSERT_PADDING_BYTES(0x4);
};
static_assert(sizeof(Joycon_InputReportNfcIr) == 0x29, "Joycon_InputReportNfcIr is an invalid size");
#pragma pack(pop)

struct Joycon_NFCReadBlock
{
    uint8_t start;
    uint8_t end;
};
static_assert(sizeof(Joycon_NFCReadBlock) == 0x2, "Joycon_NFCReadBlock is an invalid size");

struct Joycon_NFCReadBlockCommand
{
    uint8_t block_count{};
    std::array<Joycon_NFCReadBlock, 4> blocks{};
};
static_assert(sizeof(Joycon_NFCReadBlockCommand) == 0x9, "Joycon_NFCReadBlockCommand is an invalid size");

struct Joycon_NFCReadCommandData
{
    uint8_t unknown;
    uint8_t uuid_length;
    Joycon_TagUUID uid;
    Joycon_NFCTagType tag_type;
    Joycon_NFCReadBlockCommand read_block;
};
static_assert(sizeof(Joycon_NFCReadCommandData) == 0x13, "Joycon_NFCReadCommandData is an invalid size");

#pragma pack(push, 1)
struct Joycon_NFCWriteCommandData
{
    uint8_t unknown;
    uint8_t uuid_length;
    Joycon_TagUUID uid;
    Joycon_NFCTagType tag_type;
    uint8_t unknown2;
    uint8_t unknown3;
    uint8_t unknown4;
    uint8_t unknown5;
    uint8_t unknown6;
    uint8_t unknown7;
    uint8_t unknown8;
    uint8_t magic;
    u16_be write_count;
    uint8_t amiibo_version;
};
static_assert(sizeof(Joycon_NFCWriteCommandData) == 0x15, "Joycon_NFCWriteCommandData is an invalid size");
#pragma pack(pop)

struct Joycon_MifareCommandData
{
    uint8_t unknown1;
    uint8_t unknown2;
    uint8_t number_of_short_bytes;
    Joycon_MifareUUID uid;
};
static_assert(sizeof(Joycon_MifareCommandData) == 0x7, "Joycon_MifareCommandData is an invalid size");

struct Joycon_NFCPollingCommandData
{
    uint8_t enable_mifare;
    uint8_t unknown_1;
    uint8_t unknown_2;
    uint8_t unknown_3;
    uint8_t unknown_4;
};
static_assert(sizeof(Joycon_NFCPollingCommandData) == 0x05, "Joycon_NFCPollingCommandData is an invalid size");

struct Joycon_NFCRequestState
{
    Joycon_NFCCommand command_argument;
    uint8_t block_id;
    uint8_t packet_id;
    Joycon_MCUPacketFlag packet_flag;
    uint8_t data_length;
    union
    {
        std::array<uint8_t, 0x1F> raw_data;
        Joycon_NFCReadCommandData nfc_read;
        Joycon_NFCPollingCommandData nfc_polling;
    };
    uint8_t crc;
    INSERT_PADDING_BYTES(0x1);
};
static_assert(sizeof(Joycon_NFCRequestState) == 0x26, "Joycon_NFCRequestState is an invalid size");

struct Joycon_NFCDataChunk
{
    uint8_t nfc_page;
    uint8_t data_size;
    std::array<uint8_t, 0xFF> data;
};

struct Joycon_NFCWritePackage
{
    Joycon_NFCWriteCommandData command_data;
    uint8_t number_of_chunks;
    std::array<Joycon_NFCDataChunk, 4> data_chunks;
};

struct Joycon_MifareReadChunk
{
    Joycon_MifareCmd command;
    std::array<uint8_t, 0x6> sector_key;
    uint8_t sector;
};

struct Joycon_MifareWriteChunk
{
    Joycon_MifareCmd command;
    std::array<uint8_t, 0x6> sector_key;
    uint8_t sector;
    std::array<uint8_t, 0x10> data;
};

struct Joycon_MifareReadData
{
    uint8_t sector;
    std::array<uint8_t, 0x10> data;
};

struct Joycon_MifareReadPackage
{
    Joycon_MifareCommandData command_data;
    std::array<Joycon_MifareReadChunk, 0x10> data_chunks;
};

struct Joycon_MifareWritePackage
{
    Joycon_MifareCommandData command_data;
    std::array<Joycon_MifareWriteChunk, 0x10> data_chunks;
};

struct Joycon_TagInfo
{
    uint8_t uuid_length;
    uint8_t protocol;
    uint8_t tag_type;
    std::array<uint8_t, 10> uuid;
};

struct Joycon_IrsConfigure
{
    Joycon_MCUCommand command;
    Joycon_MCUSubCommand sub_command;
    Joycon_IrsMode irs_mode;
    Joycon_IrsFragments number_of_fragments;
    uint16_t mcu_major_version;
    uint16_t mcu_minor_version;
    INSERT_PADDING_BYTES(0x1D);
    uint8_t crc;
};
static_assert(sizeof(Joycon_IrsConfigure) == 0x26, "Joycon_IrsConfigure is an invalid size");

#pragma pack(push, 1)
struct Joycon_IrsRegister
{
    Joycon_IrRegistersAddress address;
    uint8_t value;
};
static_assert(sizeof(Joycon_IrsRegister) == 0x3, "Joycon_IrsRegister is an invalid size");

struct Joycon_IrsWriteRegisters
{
    Joycon_MCUCommand command;
    Joycon_MCUSubCommand sub_command;
    uint8_t number_of_registers;
    std::array<Joycon_IrsRegister, 9> registers;
    INSERT_PADDING_BYTES(0x7);
    uint8_t crc;
};
static_assert(sizeof(Joycon_IrsWriteRegisters) == 0x26, "Joycon_IrsWriteRegisters is an invalid size");
#pragma pack(pop)

struct Joycon_FirmwareVersion
{
    uint8_t major;
    uint8_t minor;
};
static_assert(sizeof(Joycon_FirmwareVersion) == 0x2, "Joycon_FirmwareVersion is an invalid size");

struct Joycon_DeviceInfo
{
    Joycon_FirmwareVersion firmware;
    std::array<uint8_t, 2> unknown_1;
    Joycon_MacAddress mac_address;
    std::array<uint8_t, 2> unknown_2;
};
static_assert(sizeof(Joycon_DeviceInfo) == 0xC, "Joycon_DeviceInfo is an invalid size");

struct Joycon_MotionStatus
{
    bool is_enabled;
    uint64_t delta_time;
    Joycon_GyroSensitivity gyro_sensitivity;
    Joycon_AccelerometerSensitivity accelerometer_sensitivity;
};

struct Joycon_RingStatus
{
    bool is_enabled;
    int16_t default_value;
    int16_t max_value;
    int16_t min_value;
};

struct Joycon_VibrationPacket
{
    Joycon_OutputReport output_report;
    uint8_t packet_counter;
    std::array<uint8_t, 0x8> vibration_data;
};
static_assert(sizeof(Joycon_VibrationPacket) == 0xA, "Joycon_VibrationPacket is an invalid size");

struct Joycon_SubCommandPacket
{
    Joycon_OutputReport output_report;
    uint8_t packet_counter;
    INSERT_PADDING_BYTES(0x8); // This contains vibration data
    union
    {
        Joycon_SubCommand sub_command;
        Joycon_MCUSubCommand mcu_sub_command;
    };
    std::array<uint8_t, 0x26> command_data;
};
static_assert(sizeof(Joycon_SubCommandPacket) == 0x31, "Joycon_SubCommandPacket is an invalid size");

#pragma pack(push, 1)
struct Joycon_ReadSpiPacket
{
    Joycon_SpiAddress spi_address;
    INSERT_PADDING_BYTES(0x2);
    uint8_t size;
};
static_assert(sizeof(Joycon_ReadSpiPacket) == 0x5, "Joycon_ReadSpiPacket is an invalid size");

struct Joycon_SubCommandResponse
{
    Joycon_InputReportPassive input_report;
    Joycon_SubCommand sub_command;
    union
    {
        std::array<uint8_t, 0x30> command_data;
        Joycon_SpiAddress spi_address;              // Reply from SPI_FLASH_READ subcommand
        Joycon_ExternalDeviceId external_device_id; // Reply from GET_EXTERNAL_DEVICE_INFO subcommand
        Joycon_DeviceInfo device_info;              // Reply from REQ_DEV_INFO subcommand
    };
    uint8_t crc;
};
static_assert(sizeof(Joycon_SubCommandResponse) == 0x40, "Joycon_SubCommandResponse is an invalid size");
#pragma pack(pop)

struct Joycon_MCUCommandResponse
{
    Joycon_InputReportNfcIr input_report;
    INSERT_PADDING_BYTES(0x8);
    Joycon_MCUReport mcu_report;
    std::array<uint8_t, 0x13D> mcu_data;
    uint8_t crc;
};
static_assert(sizeof(Joycon_MCUCommandResponse) == 0x170, "Joycon_MCUCommandResponse is an invalid size");

struct JoyconCallbacks
{
    std::function<void(Joycon_Battery)> on_battery_data;
    std::function<void(Joycon_Color)> on_color_data;
    std::function<void(int, bool)> on_button_data;
    std::function<void(int, float)> on_stick_data;
    std::function<void(int, const Joycon_MotionData &)> on_motion_data;
    std::function<void(float)> on_ring_data;
    std::function<void(const Joycon_TagInfo &)> on_amiibo_data;
    std::function<void(const std::vector<uint8_t> &, Joycon_IrsResolution)> on_camera_data;
};
