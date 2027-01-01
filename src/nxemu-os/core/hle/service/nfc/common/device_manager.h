// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <optional>
#include <span>

#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nfc/mifare_types.h"
#include "core/hle/service/nfc/nfc_types.h"
#include "core/hle/service/nfp/nfp_types.h"
#include "core/hle/service/service.h"
#include "hid_core/hid_types.h"

namespace SaveState {
class Archive;
}

namespace Service::Set {
class ISystemSettingsServer;
}

namespace Service::NFC {
class NfcDevice;

class DeviceManager {
public:
    explicit DeviceManager(Core::System& system_, KernelHelpers::ServiceContext& service_context_);
    ~DeviceManager();

    // Nfc device manager
    Result Initialize();
    Result Finalize();
    Result ListDevices(std::vector<uint64_t>& nfp_devices, std::size_t max_allowed_devices,
                       bool skip_fatal_errors) const;
    DeviceState GetDeviceState(uint64_t device_handle) const;
    Result GetNpadId(uint64_t device_handle, NpadIdType& npad_id);
    Kernel::KReadableEvent& AttachAvailabilityChangeEvent() const;
    Result StartDetection(uint64_t device_handle, NfcProtocol tag_protocol);
    Result StopDetection(uint64_t device_handle);
    Result GetTagInfo(uint64_t device_handle, NFP::TagInfo& tag_info);
    Result AttachActivateEvent(Kernel::KReadableEvent** event, uint64_t device_handle) const;
    Result AttachDeactivateEvent(Kernel::KReadableEvent** event, uint64_t device_handle) const;
    Result ReadMifare(uint64_t device_handle,
                      const std::span<const MifareReadBlockParameter> read_parameters,
                      std::span<MifareReadBlockData> read_data);
    Result WriteMifare(uint64_t device_handle,
                       std::span<const MifareWriteBlockParameter> write_parameters);
    Result SendCommandByPassThrough(uint64_t device_handle, const int64_t& timeout,
                                    std::span<const uint8_t> command_data, std::span<uint8_t> out_data);

    // Nfp device manager
    Result Mount(uint64_t device_handle, NFP::ModelType model_type, NFP::MountTarget mount_target);
    Result Unmount(uint64_t device_handle);
    Result OpenApplicationArea(uint64_t device_handle, uint32_t access_id);
    Result GetApplicationArea(uint64_t device_handle, std::span<uint8_t> data);
    Result SetApplicationArea(uint64_t device_handle, std::span<const uint8_t> data);
    Result Flush(uint64_t device_handle);
    Result Restore(uint64_t device_handle);
    Result CreateApplicationArea(uint64_t device_handle, uint32_t access_id, std::span<const uint8_t> data);
    Result GetRegisterInfo(uint64_t device_handle, NFP::RegisterInfo& register_info);
    Result GetCommonInfo(uint64_t device_handle, NFP::CommonInfo& common_info);
    Result GetModelInfo(uint64_t device_handle, NFP::ModelInfo& model_info);
    uint32_t GetApplicationAreaSize() const;
    Result RecreateApplicationArea(uint64_t device_handle, uint32_t access_id, std::span<const uint8_t> data);
    Result Format(uint64_t device_handle);
    Result GetAdminInfo(uint64_t device_handle, NFP::AdminInfo& admin_info);
    Result GetRegisterInfoPrivate(uint64_t device_handle, NFP::RegisterInfoPrivate& register_info);
    Result SetRegisterInfoPrivate(uint64_t device_handle, const NFP::RegisterInfoPrivate& register_info);
    Result DeleteRegisterInfo(uint64_t device_handle);
    Result DeleteApplicationArea(uint64_t device_handle);
    Result ExistsApplicationArea(uint64_t device_handle, bool& has_application_area);
    Result GetAll(uint64_t device_handle, NFP::NfpData& nfp_data);
    Result SetAll(uint64_t device_handle, const NFP::NfpData& nfp_data);
    Result FlushDebug(uint64_t device_handle);
    Result BreakTag(uint64_t device_handle, NFP::BreakType break_type);
    Result ReadBackupData(uint64_t device_handle, std::span<uint8_t> data);
    Result WriteBackupData(uint64_t device_handle, std::span<const uint8_t> data);
    Result WriteNtf(uint64_t device_handle, NFP::WriteType, std::span<const uint8_t> data);

    void Serialize(SaveState::Archive& ar);

private:
    Result IsNfcEnabled() const;
    Result IsNfcParameterSet() const;
    Result IsNfcInitialized() const;

    Result CheckHandleOnList(uint64_t device_handle, std::span<const uint64_t> device_list) const;

    Result GetDeviceFromHandle(uint64_t handle, std::shared_ptr<NfcDevice>& device,
                               bool check_state) const;

    Result GetDeviceHandle(uint64_t handle, std::shared_ptr<NfcDevice>& device) const;
    Result VerifyDeviceResult(std::shared_ptr<NfcDevice> device, Result operation_result);
    Result CheckDeviceState(std::shared_ptr<NfcDevice> device) const;

    std::optional<std::shared_ptr<NfcDevice>> GetNfcDevice(uint64_t handle);
    const std::optional<std::shared_ptr<NfcDevice>> GetNfcDevice(uint64_t handle) const;

    bool is_initialized = false;
    int64_t time_since_last_error = 0;
    mutable std::mutex mutex;
    std::array<std::shared_ptr<NfcDevice>, 10> devices{};

    Core::System& system;
    KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* availability_change_event;
    std::shared_ptr<Service::Set::ISystemSettingsServer> m_set_sys;
};

} // namespace Service::NFC
