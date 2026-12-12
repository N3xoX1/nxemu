// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu_common/format.h"

#include "input_settings.h"
#include "joycon/joycon.h"
#include "joycon/joycon_driver.h"
#include "joycon/joycon_types.h"
#include "yuzu_common/param_package.h"
#include "yuzu_common/polyfill_ranges.h"
#include "yuzu_common/polyfill_thread.h"
#include "yuzu_common/thread.h"

Joycons::Joycons(const std::string & input_engine_) :
    InputEngine(input_engine_)
{
    // Avoid conflicting with SDL driver
    if (!inputSettings.enable_joycon_driver && !inputSettings.enable_procon_driver)
    {
        return;
    }
    LOG_INFO(Input, "Joycon driver Initialization started");
    const int init_res = SDL_hid_init();
    if (init_res == 0)
    {
        Setup();
    }
    else
    {
        LOG_ERROR(Input, "Hidapi could not be initialized. failed with error = {}", init_res);
    }
}

Joycons::~Joycons()
{
    Reset();
}

void Joycons::Reset()
{
    m_scanThread = {};
    for (const std::shared_ptr<JoyconDriver> & device : m_leftJoycons)
    {
        if (!device)
        {
            continue;
        }
        device->Stop();
    }
    for (const std::shared_ptr<JoyconDriver> & device : m_rightJoycons)
    {
        if (!device)
        {
            continue;
        }
        device->Stop();
    }
    for (const std::shared_ptr<JoyconDriver> & device : m_proController)
    {
        if (!device)
        {
            continue;
        }
        device->Stop();
    }
    SDL_hid_exit();
}

void Joycons::Setup()
{
    u32 port = 0;
    PreSetController(GetIdentifier(0, Joycon_ControllerType::None));
    for (std::shared_ptr<JoyconDriver> & device : m_leftJoycons)
    {
        PreSetController(GetIdentifier(port, Joycon_ControllerType::Left));
        device = std::make_shared<JoyconDriver>(port++);
    }
    port = 0;
    for (std::shared_ptr<JoyconDriver> & device : m_rightJoycons)
    {
        PreSetController(GetIdentifier(port, Joycon_ControllerType::Right));
        device = std::make_shared<JoyconDriver>(port++);
    }
    port = 0;
    for (std::shared_ptr<JoyconDriver> & device : m_proController)
    {
        PreSetController(GetIdentifier(port, Joycon_ControllerType::Pro));
        device = std::make_shared<JoyconDriver>(port++);
    }

    m_scanThread = std::jthread([this](std::stop_token stop_token) { ScanThread(stop_token); });
}

void Joycons::ScanThread(std::stop_token stop_token)
{
    constexpr u16 NINTENDO_VENDOR_ID = 0x057e;
    Common::SetCurrentThreadName("JoyconScanThread");

    do
    {
        SDL_hid_device_info * devs = SDL_hid_enumerate(NINTENDO_VENDOR_ID, 0x0);
        SDL_hid_device_info * cur_dev = devs;

        while (cur_dev)
        {
            if (IsDeviceNew(cur_dev))
            {
                LOG_DEBUG(Input, "Device Found,type : {:04X} {:04X}", cur_dev->vendor_id, cur_dev->product_id);
                RegisterNewDevice(cur_dev);
            }
            cur_dev = cur_dev->next;
        }

        SDL_hid_free_enumeration(devs);
    } while (Common::StoppableTimedWait(stop_token, std::chrono::seconds{5}));
}

bool Joycons::IsDeviceNew(SDL_hid_device_info * device_info) const
{
    Joycon_ControllerType type{};
    Joycon_SerialNumber serial_number{};

    const InputDriverResult result = JoyconDriver::GetDeviceType(device_info, type);
    if (result != InputDriverResult::Success)
    {
        return false;
    }

    const InputDriverResult result2 = JoyconDriver::GetSerialNumber(device_info, serial_number);
    if (result2 != InputDriverResult::Success)
    {
        return false;
    }

    auto is_handle_identical = [serial_number](std::shared_ptr<JoyconDriver> device) {
        if (!device)
        {
            return false;
        }
        if (!device->IsConnected())
        {
            return false;
        }
        if (device->GetHandleSerialNumber() != serial_number)
        {
            return false;
        }
        return true;
    };

    // Check if device already exist
    switch (type)
    {
    case Joycon_ControllerType::Left:
        if (!inputSettings.enable_joycon_driver)
        {
            return false;
        }
        for (const std::shared_ptr<JoyconDriver> & device : m_leftJoycons)
        {
            if (is_handle_identical(device))
            {
                return false;
            }
        }
        break;
    case Joycon_ControllerType::Right:
        if (!inputSettings.enable_joycon_driver)
        {
            return false;
        }
        for (const std::shared_ptr<JoyconDriver> & device : m_rightJoycons)
        {
            if (is_handle_identical(device))
            {
                return false;
            }
        }
        break;
    case Joycon_ControllerType::Pro:
        if (!inputSettings.enable_procon_driver)
        {
            return false;
        }
        for (const std::shared_ptr<JoyconDriver> & device : m_proController)
        {
            if (is_handle_identical(device))
            {
                return false;
            }
        }
        break;
    default:
        return false;
    }

    return true;
}

void Joycons::RegisterNewDevice(SDL_hid_device_info * device_info)
{
    Joycon_ControllerType type{};
    InputDriverResult result = JoyconDriver::GetDeviceType(device_info, type);
    std::shared_ptr<JoyconDriver> handle = GetNextFreeHandle(type);
    if (handle == nullptr)
    {
        LOG_WARNING(Input, "No free handles available");
        return;
    }
    if (result == InputDriverResult::Success)
    {
        result = handle->RequestDeviceAccess(device_info);
    }
    if (result == InputDriverResult::Success)
    {
        LOG_WARNING(Input, "Initialize device");

        const std::size_t port = handle->GetDevicePort();
        const JoyconCallbacks callbacks{
            .on_battery_data = {[this, port, type](Joycon_Battery value) {
                OnBatteryUpdate(port, type, value);
            }},
            .on_color_data = {[this, port, type](Joycon_Color value) {
                OnColorUpdate(port, type, value);
            }},
            .on_button_data = {[this, port, type](int id, bool value) {
                OnButtonUpdate(port, type, id, value);
            }},
            .on_stick_data = {[this, port, type](int id, f32 value) {
                OnStickUpdate(port, type, id, value);
            }},
            .on_motion_data = {[this, port, type](int id, const Joycon_MotionData & value) {
                OnMotionUpdate(port, type, id, value);
            }},
            .on_ring_data = {[this](f32 ring_data) {
                OnRingConUpdate(ring_data);
            }},
            .on_amiibo_data = {[this, port, type](const Joycon_TagInfo & tag_info) {
                OnAmiiboUpdate(port, type, tag_info);
            }},
            .on_camera_data = {[this, port](const std::vector<u8> & camera_data, Joycon_IrsResolution format) {
                OnCameraUpdate(port, camera_data, format);
            }},
        };

        handle->InitializeDevice();
        handle->SetCallbacks(callbacks);
    }
}

std::shared_ptr<JoyconDriver> Joycons::GetNextFreeHandle(Joycon_ControllerType type) const
{
    if (type == Joycon_ControllerType::Left)
    {
        const JoyconHandles::const_iterator unconnected_device = std::ranges::find_if(m_leftJoycons, [](const std::shared_ptr<JoyconDriver> & device) { return !device->IsConnected(); });
        if (unconnected_device != m_leftJoycons.end())
        {
            return *unconnected_device;
        }
    }
    if (type == Joycon_ControllerType::Right)
    {
        const JoyconHandles::const_iterator unconnected_device = std::ranges::find_if(m_rightJoycons, [](const std::shared_ptr<JoyconDriver> & device) { return !device->IsConnected(); });

        if (unconnected_device != m_rightJoycons.end())
        {
            return *unconnected_device;
        }
    }
    if (type == Joycon_ControllerType::Pro)
    {
        const JoyconHandles::const_iterator unconnected_device = std::ranges::find_if(m_proController, [](const std::shared_ptr<JoyconDriver> & device) { return !device->IsConnected(); });

        if (unconnected_device != m_proController.end())
        {
            return *unconnected_device;
        }
    }
    return nullptr;
}

bool Joycons::IsVibrationEnabled(const PadIdentifier & identifier)
{
    const std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return false;
    }
    return handle->IsVibrationEnabled();
}

InputDriverResult Joycons::SetVibration(const PadIdentifier & identifier, const VibrationStatus & vibration)
{
    const Joycon_VibrationValue native_vibration{
        .low_amplitude = vibration.low_amplitude,
        .low_frequency = vibration.low_frequency,
        .high_amplitude = vibration.high_amplitude,
        .high_frequency = vibration.high_frequency,
    };
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputDriverResult::InvalidHandle;
    }

    handle->SetVibration(native_vibration);
    return InputDriverResult::Success;
}

InputDriverResult Joycons::SetLeds(const PadIdentifier & identifier, const LedStatus & led_status)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputDriverResult::InvalidHandle;
    }
    int led_config = led_status.led_1 ? 1 : 0;
    led_config += led_status.led_2 ? 2 : 0;
    led_config += led_status.led_3 ? 4 : 0;
    led_config += led_status.led_4 ? 8 : 0;

    return handle->SetLedConfig(static_cast<u8>(led_config));
}

InputDriverResult Joycons::SetCameraFormat(const PadIdentifier & identifier, InputCameraFormat camera_format)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputDriverResult::InvalidHandle;
    }
    return handle->SetIrsConfig(Joycon_IrsMode::ImageTransfer, static_cast<Joycon_IrsResolution>(camera_format));
};

InputNfcState Joycons::SupportsNfc([[maybe_unused]] const PadIdentifier & identifier_) const
{
    return InputNfcState::Success;
};

InputNfcState Joycons::StartNfcPolling(const PadIdentifier & identifier)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputNfcState::Unknown;
    }
    return TranslateDriverResult(handle->StartNfcPolling());
};

InputNfcState Joycons::StopNfcPolling(const PadIdentifier & identifier)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputNfcState::Unknown;
    }
    return TranslateDriverResult(handle->StopNfcPolling());
};

InputNfcState Joycons::ReadAmiiboData(const PadIdentifier & identifier, std::vector<u8> & out_data)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputNfcState::Unknown;
    }
    return TranslateDriverResult(handle->ReadAmiiboData(out_data));
}

InputNfcState Joycons::WriteNfcData(const PadIdentifier & identifier, const std::vector<u8> & data)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputNfcState::Unknown;
    }
    return TranslateDriverResult(handle->WriteNfcData(data));
};

InputNfcState Joycons::ReadMifareData(const PadIdentifier & identifier, const InputMifareRequest & request, InputMifareRequest & data)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputNfcState::Unknown;
    }

    const Joycon_MifareCmd command = static_cast<Joycon_MifareCmd>(request.data[0].command);
    std::vector<Joycon_MifareReadChunk> read_request{};
    for (const InputMifareData & request_data : request.data)
    {
        if (request_data.command == 0)
        {
            continue;
        }
        Joycon_MifareReadChunk chunk = {
            .command = command,
            .sector_key = {},
            .sector = request_data.sector,
        };
        memcpy(chunk.sector_key.data(), request_data.key, sizeof(Joycon_MifareReadChunk::sector_key));
        read_request.emplace_back(chunk);
    }

    std::vector<Joycon_MifareReadData> read_data(read_request.size());
    const InputDriverResult result = handle->ReadMifareData(read_request, read_data);
    if (result == InputDriverResult::Success)
    {
        for (std::size_t i = 0; i < read_request.size(); i++)
        {
            InputMifareData & block = data.data[i];
            block = {
                .command = static_cast<u8>(command),
                .sector = read_data[i].sector,
                .key = {},
                .data = {},
            };
            memcpy(block.data, read_data[i].data.data(), sizeof(block.data));
        }
    }
    return TranslateDriverResult(result);
};

InputNfcState Joycons::WriteMifareData(const PadIdentifier & identifier, const InputMifareRequest & request)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        return InputNfcState::Unknown;
    }

    const Joycon_MifareCmd command = static_cast<Joycon_MifareCmd>(request.data[0].command);
    std::vector<Joycon_MifareWriteChunk> write_request{};
    for (const InputMifareData & request_data : request.data)
    {
        if (request_data.command == 0)
        {
            continue;
        }
        Joycon_MifareWriteChunk chunk = {
            .command = command,
            .sector_key = {},
            .sector = request_data.sector,
            .data = {},
        };
        memcpy(chunk.sector_key.data(), request_data.key, sizeof(Joycon_MifareReadChunk::sector_key));
        memcpy(chunk.data.data(), request_data.data, sizeof(Joycon_MifareWriteChunk::data));
        write_request.emplace_back(chunk);
    }

    return TranslateDriverResult(handle->WriteMifareData(write_request));
};

InputDriverResult Joycons::SetPollingMode(const PadIdentifier & identifier, const InputPollingMode polling_mode)
{
    std::shared_ptr<JoyconDriver> handle = GetHandle(identifier);
    if (handle == nullptr)
    {
        LOG_ERROR(Input, "Invalid handle {}", identifier.port);
        return InputDriverResult::InvalidHandle;
    }

    switch (polling_mode)
    {
    case InputPollingMode::Active:
        return handle->SetActiveMode();
    case InputPollingMode::Passive:
        return handle->SetPassiveMode();
    case InputPollingMode::IR:
        return handle->SetIrMode();
    case InputPollingMode::NFC:
        return handle->SetNfcMode();
    case InputPollingMode::Ring:
        return handle->SetRingConMode();
    default:
        return InputDriverResult::NotSupported;
    }
}

void Joycons::OnBatteryUpdate(std::size_t port, Joycon_ControllerType type, Joycon_Battery value)
{
    const PadIdentifier identifier = GetIdentifier(port, type);
    if (value.charging != 0)
    {
        SetBattery(identifier, BatteryLevel::Charging);
        return;
    }

    BatteryLevel battery{};
    switch (value.status)
    {
    case 0:
        battery = BatteryLevel::Empty;
        break;
    case 1:
        battery = BatteryLevel::Critical;
        break;
    case 2:
        battery = BatteryLevel::Low;
        break;
    case 3:
        battery = BatteryLevel::Medium;
        break;
    case 4:
    default:
        battery = BatteryLevel::Full;
        break;
    }
    SetBattery(identifier, battery);
}

void Joycons::OnColorUpdate(std::size_t port, Joycon_ControllerType type, const Joycon_Color & value)
{
    const PadIdentifier identifier = GetIdentifier(port, type);
    InputBodyColor color{
        .body = value.body,
        .buttons = value.buttons,
        .left_grip = value.left_grip,
        .right_grip = value.right_grip,
    };
    SetColor(identifier, color);
}

void Joycons::OnButtonUpdate(std::size_t port, Joycon_ControllerType type, int id, bool value)
{
    const PadIdentifier identifier = GetIdentifier(port, type);
    SetButton(identifier, id, value);
}

void Joycons::OnStickUpdate(std::size_t port, Joycon_ControllerType type, int id, f32 value)
{
    const PadIdentifier identifier = GetIdentifier(port, type);
    SetAxis(identifier, id, value);
}

void Joycons::OnMotionUpdate(std::size_t port, Joycon_ControllerType type, int id, const Joycon_MotionData & value)
{
    const PadIdentifier identifier = GetIdentifier(port, type);
    BasicMotion motion_data{
        .gyro_x = value.gyro_x,
        .gyro_y = value.gyro_y,
        .gyro_z = value.gyro_z,
        .accel_x = value.accel_x,
        .accel_y = value.accel_y,
        .accel_z = value.accel_z,
        .delta_timestamp = 15000,
    };
    SetMotion(identifier, id, motion_data);
}

void Joycons::OnRingConUpdate(f32 ring_data)
{
    // To simplify ring detection it will always be mapped to an empty identifier for all
    // controllers
    static constexpr PadIdentifier JOYCON_RING_CON_IDENTIFIER = {
        .guid = Common::UUID{},
        .port = 0,
        .pad = 0,
    };
    SetAxis(JOYCON_RING_CON_IDENTIFIER, 100, ring_data);
}

void Joycons::OnAmiiboUpdate(std::size_t port, Joycon_ControllerType type, const Joycon_TagInfo & tag_info)
{
    const PadIdentifier identifier = GetIdentifier(port, type);
    const InputNfcState nfc_state = tag_info.uuid_length == 0 ? InputNfcState::AmiiboRemoved : InputNfcState::NewAmiibo;

    InputNfcStatus nfc_status{
        .state = nfc_state,
        .uuid_length = tag_info.uuid_length,
        .protocol = tag_info.protocol,
        .tag_type = tag_info.tag_type,
        .uuid = {},
    };
    memcpy(nfc_status.uuid, tag_info.uuid.data(), sizeof(nfc_status.uuid));

    SetNfc(identifier, nfc_status);
}

void Joycons::OnCameraUpdate(std::size_t port, const std::vector<u8> & camera_data, Joycon_IrsResolution format)
{
    const PadIdentifier identifier = GetIdentifier(port, Joycon_ControllerType::Right);
    SetCamera(identifier, {static_cast<InputCameraFormat>(format), camera_data});
}

std::shared_ptr<JoyconDriver> Joycons::GetHandle(PadIdentifier identifier) const
{
    auto is_handle_active = [&](std::shared_ptr<JoyconDriver> device) {
        if (!device)
        {
            return false;
        }
        if (!device->IsConnected())
        {
            return false;
        }
        if (device->GetDevicePort() == identifier.port)
        {
            return true;
        }
        return false;
    };
    const Joycon_ControllerType type = static_cast<Joycon_ControllerType>(identifier.pad);

    if (type == Joycon_ControllerType::Left)
    {
        const JoyconHandles::const_iterator matching_device = std::ranges::find_if(m_leftJoycons, is_handle_active);

        if (matching_device != m_leftJoycons.end())
        {
            return *matching_device;
        }
    }

    if (type == Joycon_ControllerType::Right)
    {
        const JoyconHandles::const_iterator matching_device = std::ranges::find_if(m_rightJoycons, is_handle_active);

        if (matching_device != m_rightJoycons.end())
        {
            return *matching_device;
        }
    }

    if (type == Joycon_ControllerType::Pro)
    {
        const JoyconHandles::const_iterator matching_device = std::ranges::find_if(m_proController, is_handle_active);

        if (matching_device != m_proController.end())
        {
            return *matching_device;
        }
    }

    return nullptr;
}

PadIdentifier Joycons::GetIdentifier(std::size_t port, Joycon_ControllerType type) const
{
    const std::array<u8, 16> guid{0, 0, 0, 0, 0, 0, 0, 0,
                                  0, 0, 0, 0, 0, 0, 0, static_cast<u8>(type)};
    return {
        .guid = Common::UUID{guid},
        .port = port,
        .pad = static_cast<std::size_t>(type),
    };
}

Common::ParamPackage Joycons::GetParamPackage(std::size_t port, Joycon_ControllerType type) const
{
    const PadIdentifier identifier = GetIdentifier(port, type);
    return {
        {"engine", GetEngineName()},
        {"guid", identifier.guid.RawString()},
        {"port", std::to_string(identifier.port)},
        {"pad", std::to_string(identifier.pad)},
    };
}

std::vector<Common::ParamPackage> Joycons::GetInputDevices() const
{
    std::vector<Common::ParamPackage> devices{};

    auto add_entry = [&](std::shared_ptr<JoyconDriver> device) {
        if (!device)
        {
            return;
        }
        if (!device->IsConnected())
        {
            return;
        }
        Common::ParamPackage param = GetParamPackage(device->GetDevicePort(), device->GetHandleDeviceType());
        std::string name = fmt::format("{} {}", JoyconName(device->GetHandleDeviceType()), device->GetDevicePort() + 1);
        param.Set("display", std::move(name));
        devices.emplace_back(param);
    };

    for (const std::shared_ptr<JoyconDriver> & controller : m_leftJoycons)
    {
        add_entry(controller);
    }
    for (const std::shared_ptr<JoyconDriver> & controller : m_rightJoycons)
    {
        add_entry(controller);
    }
    for (const std::shared_ptr<JoyconDriver> & controller : m_proController)
    {
        add_entry(controller);
    }

    // List dual joycon pairs
    for (std::size_t i = 0; i < JOYCON_MAX_SUPPORTED_CONTROLLERS; i++)
    {
        if (!m_leftJoycons[i] || !m_rightJoycons[i])
        {
            continue;
        }
        if (!m_leftJoycons[i]->IsConnected() || !m_rightJoycons[i]->IsConnected())
        {
            continue;
        }
        Common::ParamPackage main_param = GetParamPackage(i, m_leftJoycons[i]->GetHandleDeviceType());
        const Common::ParamPackage second_param = GetParamPackage(i, m_rightJoycons[i]->GetHandleDeviceType());
        const Joycon_ControllerType type = Joycon_ControllerType::Dual;
        std::string name = fmt::format("{} {}", JoyconName(type), i + 1);

        main_param.Set("display", std::move(name));
        main_param.Set("guid2", second_param.Get("guid", ""));
        main_param.Set("pad", std::to_string(static_cast<size_t>(type)));
        devices.emplace_back(main_param);
    }

    return devices;
}

ButtonMapping Joycons::GetButtonMappingForDevice(const IParamPackage & params)
{
    static constexpr std::array<std::tuple<NativeButtonValues, Joycon_PadButton, bool>,
                                18>
        SWITCH_TO_JOYCON_BUTTON = {
            std::tuple{NativeButtonValues::A, Joycon_PadButton::A, true},
            {NativeButtonValues::B, Joycon_PadButton::B, true},
            {NativeButtonValues::X, Joycon_PadButton::X, true},
            {NativeButtonValues::Y, Joycon_PadButton::Y, true},
            {NativeButtonValues::DLeft, Joycon_PadButton::Left, false},
            {NativeButtonValues::DUp, Joycon_PadButton::Up, false},
            {NativeButtonValues::DRight, Joycon_PadButton::Right, false},
            {NativeButtonValues::DDown, Joycon_PadButton::Down, false},
            {NativeButtonValues::L, Joycon_PadButton::L, false},
            {NativeButtonValues::R, Joycon_PadButton::R, true},
            {NativeButtonValues::ZL, Joycon_PadButton::ZL, false},
            {NativeButtonValues::ZR, Joycon_PadButton::ZR, true},
            {NativeButtonValues::Plus, Joycon_PadButton::Plus, true},
            {NativeButtonValues::Minus, Joycon_PadButton::Minus, false},
            {NativeButtonValues::Home, Joycon_PadButton::Home, true},
            {NativeButtonValues::Screenshot, Joycon_PadButton::Capture, false},
            {NativeButtonValues::LStick, Joycon_PadButton::StickL, false},
            {NativeButtonValues::RStick, Joycon_PadButton::StickR, true},
        };

    if (!params.Has("port"))
    {
        return {};
    }

    ButtonMapping mapping{};
    for (const auto & [switch_button, joycon_button, side] : SWITCH_TO_JOYCON_BUTTON)
    {
        const std::size_t port = static_cast<std::size_t>(params.GetInt("port", 0));
        Joycon_ControllerType pad = static_cast<Joycon_ControllerType>(params.GetInt("pad", 0));
        if (pad == Joycon_ControllerType::Dual)
        {
            pad = side ? Joycon_ControllerType::Right : Joycon_ControllerType::Left;
        }

        Common::ParamPackage button_params = GetParamPackage(port, pad);
        button_params.Set("button", static_cast<int>(joycon_button));
        mapping.insert_or_assign(switch_button, std::move(button_params));
    }

    // Map SL and SR buttons for left joycons
    if (params.GetInt("pad", 0) == static_cast<int>(Joycon_ControllerType::Left))
    {
        const std::size_t port = static_cast<std::size_t>(params.GetInt("port", 0));
        Common::ParamPackage button_params = GetParamPackage(port, Joycon_ControllerType::Left);

        Common::ParamPackage sl_button_params = button_params;
        Common::ParamPackage sr_button_params = button_params;
        sl_button_params.Set("button", static_cast<int>(Joycon_PadButton::LeftSL));
        sr_button_params.Set("button", static_cast<int>(Joycon_PadButton::LeftSR));
        mapping.insert_or_assign(NativeButtonValues::SLLeft, std::move(sl_button_params));
        mapping.insert_or_assign(NativeButtonValues::SRLeft, std::move(sr_button_params));
    }

    // Map SL and SR buttons for right joycons
    if (params.GetInt("pad", 0) == static_cast<int>(Joycon_ControllerType::Right))
    {
        const std::size_t port = static_cast<std::size_t>(params.GetInt("port", 0));
        Common::ParamPackage button_params = GetParamPackage(port, Joycon_ControllerType::Right);

        Common::ParamPackage sl_button_params = button_params;
        Common::ParamPackage sr_button_params = button_params;
        sl_button_params.Set("button", static_cast<int>(Joycon_PadButton::RightSL));
        sr_button_params.Set("button", static_cast<int>(Joycon_PadButton::RightSR));
        mapping.insert_or_assign(NativeButtonValues::SLRight, std::move(sl_button_params));
        mapping.insert_or_assign(NativeButtonValues::SRRight, std::move(sr_button_params));
    }

    return mapping;
}

AnalogMapping Joycons::GetAnalogMappingForDevice(const IParamPackage & params)
{
    if (!params.Has("port"))
    {
        return {};
    }

    const std::size_t port = static_cast<std::size_t>(params.GetInt("port", 0));
    Joycon_ControllerType pad_left = static_cast<Joycon_ControllerType>(params.GetInt("pad", 0));
    Joycon_ControllerType pad_right = pad_left;
    if (pad_left == Joycon_ControllerType::Dual)
    {
        pad_left = Joycon_ControllerType::Left;
        pad_right = Joycon_ControllerType::Right;
    }

    AnalogMapping mapping = {};
    Common::ParamPackage left_analog_params = GetParamPackage(port, pad_left);
    left_analog_params.Set("axis_x", static_cast<int>(Joycon_PadAxes::LeftStickX));
    left_analog_params.Set("axis_y", static_cast<int>(Joycon_PadAxes::LeftStickY));
    mapping.insert_or_assign(NativeAnalogValues::LStick, std::move(left_analog_params));
    Common::ParamPackage right_analog_params = GetParamPackage(port, pad_right);
    right_analog_params.Set("axis_x", static_cast<int>(Joycon_PadAxes::RightStickX));
    right_analog_params.Set("axis_y", static_cast<int>(Joycon_PadAxes::RightStickY));
    mapping.insert_or_assign(NativeAnalogValues::RStick, std::move(right_analog_params));
    return mapping;
}

MotionMapping Joycons::GetMotionMappingForDevice(const IParamPackage & params)
{
    if (!params.Has("port"))
    {
        return {};
    }

    const std::size_t port = static_cast<std::size_t>(params.GetInt("port", 0));
    Joycon_ControllerType pad_left = static_cast<Joycon_ControllerType>(params.GetInt("pad", 0));
    Joycon_ControllerType pad_right = pad_left;
    if (pad_left == Joycon_ControllerType::Dual)
    {
        pad_left = Joycon_ControllerType::Left;
        pad_right = Joycon_ControllerType::Right;
    }

    MotionMapping mapping = {};
    Common::ParamPackage left_motion_params = GetParamPackage(port, pad_left);
    left_motion_params.Set("motion", 0);
    mapping.insert_or_assign(NativeMotionValues::MotionLeft, std::move(left_motion_params));
    Common::ParamPackage right_Motion_params = GetParamPackage(port, pad_right);
    right_Motion_params.Set("motion", 1);
    mapping.insert_or_assign(NativeMotionValues::MotionRight, std::move(right_Motion_params));
    return mapping;
}

ButtonNames Joycons::GetUIButtonName(const IParamPackage & params) const
{
    const Joycon_PadButton button = static_cast<Joycon_PadButton>(params.GetInt("button", 0));
    switch (button)
    {
    case Joycon_PadButton::Left:
        return ButtonNames::ButtonLeft;
    case Joycon_PadButton::Right:
        return ButtonNames::ButtonRight;
    case Joycon_PadButton::Down:
        return ButtonNames::ButtonDown;
    case Joycon_PadButton::Up:
        return ButtonNames::ButtonUp;
    case Joycon_PadButton::LeftSL:
    case Joycon_PadButton::RightSL:
        return ButtonNames::TriggerSL;
    case Joycon_PadButton::LeftSR:
    case Joycon_PadButton::RightSR:
        return ButtonNames::TriggerSR;
    case Joycon_PadButton::L:
        return ButtonNames::TriggerL;
    case Joycon_PadButton::R:
        return ButtonNames::TriggerR;
    case Joycon_PadButton::ZL:
        return ButtonNames::TriggerZL;
    case Joycon_PadButton::ZR:
        return ButtonNames::TriggerZR;
    case Joycon_PadButton::A:
        return ButtonNames::ButtonA;
    case Joycon_PadButton::B:
        return ButtonNames::ButtonB;
    case Joycon_PadButton::X:
        return ButtonNames::ButtonX;
    case Joycon_PadButton::Y:
        return ButtonNames::ButtonY;
    case Joycon_PadButton::Plus:
        return ButtonNames::ButtonPlus;
    case Joycon_PadButton::Minus:
        return ButtonNames::ButtonMinus;
    case Joycon_PadButton::Home:
        return ButtonNames::ButtonHome;
    case Joycon_PadButton::Capture:
        return ButtonNames::ButtonCapture;
    case Joycon_PadButton::StickL:
        return ButtonNames::ButtonStickL;
    case Joycon_PadButton::StickR:
        return ButtonNames::ButtonStickR;
    default:
        return ButtonNames::Undefined;
    }
}

ButtonNames Joycons::GetUIName(const IParamPackage & params) const
{
    if (params.Has("button"))
    {
        return GetUIButtonName(params);
    }
    if (params.Has("axis"))
    {
        return ButtonNames::Value;
    }
    if (params.Has("motion"))
    {
        return ButtonNames::Engine;
    }

    return ButtonNames::Invalid;
}

std::string Joycons::JoyconName(Joycon_ControllerType type) const
{
    switch (type)
    {
    case Joycon_ControllerType::Left:
        return "Left Joycon";
    case Joycon_ControllerType::Right:
        return "Right Joycon";
    case Joycon_ControllerType::Pro:
        return "Pro Controller";
    case Joycon_ControllerType::Dual:
        return "Dual Joycon";
    default:
        return "Unknown Switch Controller";
    }
}

InputNfcState Joycons::TranslateDriverResult(InputDriverResult result) const
{
    switch (result)
    {
    case InputDriverResult::Success:
        return InputNfcState::Success;
    case InputDriverResult::Disabled:
        return InputNfcState::WrongDeviceState;
    case InputDriverResult::NotSupported:
        return InputNfcState::NotSupported;
    default:
        return InputNfcState::Unknown;
    }
}
