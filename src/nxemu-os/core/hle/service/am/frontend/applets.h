// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <memory>
#include <queue>
#include <type_traits>
#include <vector>

#include "core/hle/service/am/applet.h"
#include "common/swap.h"
#include <cstdint>
#include <nxemu-module-spec/operating_system.h>

union Result;

namespace Core
{
class System;
}

namespace Kernel
{
class KernelCore;
class KEvent;
class KReadableEvent;
} // namespace Kernel

namespace Service::NFP
{
enum class CabinetMode : uint8_t;
} // namespace Service::NFP

namespace Service::AM
{

class IStorage;

namespace Frontend
{

/// Copies an argument out of a storage. The game chooses the size of its storages: what a short
/// one does not hold is left zeroed.
template <typename T>
void ReadArgument(T & argument, const std::vector<uint8_t> & data, std::size_t offset = 0)
{
    static_assert(std::is_trivially_copyable_v<T>);
    argument = T{};
    if (offset < data.size())
    {
        std::memcpy(&argument, data.data() + offset, (std::min)(data.size() - offset, sizeof(T)));
    }
}

class FrontendApplet
{
public:
    explicit FrontendApplet(Core::System & system_, std::shared_ptr<Applet> applet_, LibraryAppletMode applet_mode_);
    virtual ~FrontendApplet();

    virtual void Initialize();

    virtual Result GetStatus() const = 0;
    virtual void ExecuteInteractive() = 0;
    virtual void Execute() = 0;
    virtual Result RequestExit() = 0;

    LibraryAppletMode GetLibraryAppletMode() const
    {
        return applet_mode;
    }

    bool IsInitialized() const
    {
        return initialized;
    }

protected:
    std::shared_ptr<IStorage> PopInData();
    std::shared_ptr<IStorage> PopInteractiveInData();
    void PushOutData(std::shared_ptr<IStorage> storage);
    void PushInteractiveOutData(std::shared_ptr<IStorage> storage);
    void Exit();

protected:
    Core::System & system;
    CommonArguments common_args{};
    std::weak_ptr<Applet> applet{};
    LibraryAppletMode applet_mode{};
    bool initialized{false};
};

struct FrontendAppletSet
{
    FrontendAppletSet();
    FrontendAppletSet(ICabinetApplet * cabinet_, IControllerApplet * controller_, IErrorApplet * error_, IMiiEditApplet * mii_edit_, IParentalControlsApplet * parental_controls, IPhotoViewerApplet * photo_viewer, IProfileSelectApplet * profile_select_, ISoftwareKeyboardApplet * software_keyboard_, IWebBrowserApplet * web_browser_);
    ~FrontendAppletSet();

    FrontendAppletSet(const FrontendAppletSet &) = delete;
    FrontendAppletSet & operator=(const FrontendAppletSet &) = delete;

    FrontendAppletSet(FrontendAppletSet &&) noexcept;
    FrontendAppletSet & operator=(FrontendAppletSet &&) noexcept;

    ICabinetApplet * cabinet;    
    IControllerApplet * controller;
    IErrorApplet * error;
    IMiiEditApplet * mii_edit;    
    IParentalControlsApplet * parental_controls;
    IPhotoViewerApplet * photo_viewer;
    IProfileSelectApplet * profile_select;
    ISoftwareKeyboardApplet * software_keyboard;
    IWebBrowserApplet * web_browser;
};

class FrontendAppletHolder
{
public:
    explicit FrontendAppletHolder(Core::System & system_);
    ~FrontendAppletHolder();

    const FrontendAppletSet & GetFrontendAppletSet() const;
    NFP::CabinetMode GetCabinetMode() const;
    AppletId GetCurrentAppletId() const;

    void SetFrontendAppletSet(FrontendAppletSet set);
    void SetCabinetMode(NFP::CabinetMode mode);
    void SetCurrentAppletId(AppletId applet_id);
    void SetDefaultAppletsIfMissing();
    void ClearAll();

    std::shared_ptr<FrontendApplet> GetApplet(std::shared_ptr<Applet> applet, AppletId id, LibraryAppletMode mode) const;

private:
    struct DefaultApplets;

    AppletId current_applet_id{};
    NFP::CabinetMode cabinet_mode{};

    FrontendAppletSet frontend;
    std::unique_ptr<DefaultApplets> frontendDefaults;
    Core::System & system;
};

} // namespace Frontend
} // namespace Service::AM
