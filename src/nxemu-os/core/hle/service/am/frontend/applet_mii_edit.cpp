// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <stdexcept>
#include <string_view>
#include "applets/mii_edit.h"
#include "core/hle/service/am/frontend/applet_mii_edit.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/mii/mii.h"
#include "core/hle/service/mii/mii_manager.h"
#include "core/hle/service/sm/sm.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/string_util.h"
#include "yuzu_common/assert_format.h"
#include <optional>

namespace Service::AM::Frontend
{

MiiEdit::MiiEdit(Core::System & system_, std::shared_ptr<Applet> applet_, LibraryAppletMode applet_mode_, IMiiEditApplet & frontend_) :
    FrontendApplet{system_, applet_, applet_mode_},
    frontend{frontend_}
{
}

MiiEdit::~MiiEdit() = default;

void MiiEdit::Initialize()
{
    // Note: MiiEdit is not initialized with common arguments.
    //       Instead, it is initialized by an AppletInput storage with size 0x100 bytes.
    //       Do NOT call Applet::Initialize() here.

    const std::shared_ptr<IStorage> storage = PopInData();
    ASSERT(storage != nullptr);

    const std::vector<uint8_t> applet_input_data = storage->GetData();
    ASSERT(applet_input_data.size() >= sizeof(MiiEditAppletInputCommon));

    std::memcpy(&applet_input_common, applet_input_data.data(), sizeof(MiiEditAppletInputCommon));

    LOG_INFO(Service_AM, "Initializing MiiEdit Applet with MiiEditAppletVersion={} and MiiEditAppletMode={}", applet_input_common.version, applet_input_common.applet_mode);

    switch (applet_input_common.version)
    {
    case MiiEditAppletVersion::Version3:
        ASSERT(applet_input_data.size() == sizeof(MiiEditAppletInputCommon) + sizeof(MiiEditAppletInputV3));
        std::memcpy(&applet_input_v3, applet_input_data.data() + sizeof(MiiEditAppletInputCommon), sizeof(MiiEditAppletInputV3));
        break;
    case MiiEditAppletVersion::Version4:
        ASSERT(applet_input_data.size() == sizeof(MiiEditAppletInputCommon) + sizeof(MiiEditAppletInputV4));
        std::memcpy(&applet_input_v4, applet_input_data.data() + sizeof(MiiEditAppletInputCommon), sizeof(MiiEditAppletInputV4));
        break;
    default:
        UNIMPLEMENTED_MSG("Unknown MiiEditAppletVersion={} with size={}", applet_input_common.version, applet_input_data.size());
        ASSERT(applet_input_data.size() >= sizeof(MiiEditAppletInputCommon) + sizeof(MiiEditAppletInputV4));
        std::memcpy(&applet_input_v4, applet_input_data.data() + sizeof(MiiEditAppletInputCommon), sizeof(MiiEditAppletInputV4));
        break;
    }

    manager = system.ServiceManager().GetService<Mii::IStaticService>("mii:e")->GetMiiManager();
    if (manager == nullptr)
    {
        manager = std::make_shared<Mii::MiiManager>();
    }
    manager->Initialize(metadata);
}

Result MiiEdit::GetStatus() const
{
    return ResultSuccess;
}

void MiiEdit::ExecuteInteractive()
{
    ASSERT_MSG(false, "Attempted to call interactive execution on non-interactive applet.");
}

namespace
{
void CALL MiiEditFinished(void * user_data)
{
    static_cast<MiiEdit *>(user_data)->Finish();
}

// Without the console's editor a new Mii cannot be named: it takes the user's profile name, cut to the ten characters a
// nickname holds. Nothing when there is no profile.
std::optional<Mii::Nickname> ProfileNickname()
{
    // Opens the user chosen in the settings, as the account service does.
    const Service::Account::ProfileManager profiles{};
    const Common::UUID user = profiles.GetLastOpenedUser();
    Service::Account::ProfileBase profile{};
    if (user.IsInvalid() || !profiles.GetProfileBase(user, profile))
    {
        return std::nullopt;
    }
    // The name fills the whole array when it has 32 bytes: no NUL to stop at.
    const std::string name = Common::StringFromFixedZeroTerminatedBuffer(
        std::string_view(reinterpret_cast<const char *>(profile.username.data()), profile.username.size()),
        profile.username.size());
    std::u16string text;
    try
    {
        text = Common::UTF8ToUTF16(name);
    }
    catch (const std::range_error &)
    {
        // A stored name that is not valid UTF-8
        return std::nullopt;
    }
    Mii::Nickname nickname{};
    size_t length = text.size() < Mii::MaxNameSize ? text.size() : Mii::MaxNameSize;
    // Never keep half of a character cut at the end.
    if (length > 0 && length < text.size() && text[length - 1] >= 0xD800 && text[length - 1] <= 0xDBFF)
    {
        length--;
    }
    for (size_t i = 0; i < length; i++)
    {
        nickname.data[i] = text[i];
    }
    if (!nickname.IsValid())
    {
        return std::nullopt;
    }
    return nickname;
}
} // namespace

void MiiEdit::Execute()
{
    if (is_complete)
    {
        return;
    }
    frontend.ShowMiiEdit(this, MiiEditFinished);
}

void MiiEdit::Finish()
{
    if (is_complete)
    {
        return;
    }

    // This is a default stub for each of the MiiEdit applet modes.
    switch (applet_input_common.applet_mode)
    {
    case MiiEditAppletMode::ShowMiiEdit:
    case MiiEditAppletMode::AppendMiiImage:
    case MiiEditAppletMode::UpdateMiiImage:
        MiiEditOutput(MiiEditResult::Success, 0);
        break;
    case MiiEditAppletMode::AppendMii:
    {
        Mii::StoreData store_data{};
        store_data.BuildRandom(Mii::Age::All, Mii::Gender::All, Mii::Race::All);
        store_data.SetNickname(ProfileNickname().value_or(Mii::Nickname{{u'y', u'u', u'z', u'u'}}));
        store_data.SetChecksum();
        const Result result = manager->AddOrReplace(metadata, store_data);

        if (result.IsError())
        {
            MiiEditOutput(MiiEditResult::Cancel, 0);
            break;
        }

        int32_t index = manager->FindIndex(store_data.GetCreateId(), false);

        if (index == -1)
        {
            MiiEditOutput(MiiEditResult::Cancel, 0);
            break;
        }

        MiiEditOutput(MiiEditResult::Success, index);
        break;
    }
    case MiiEditAppletMode::CreateMii:
    {
        Mii::CharInfo char_info{};
        manager->BuildRandom(char_info, Mii::Age::All, Mii::Gender::All, Mii::Race::All);
        if (const std::optional<Mii::Nickname> nickname = ProfileNickname())
        {
            const Mii::Nickname random_name = char_info.GetNickname();
            char_info.SetNickname(*nickname);
            if (char_info.Verify() != Mii::ValidationResult::NoErrors)
            {
                char_info.SetNickname(random_name);
            }
        }

        const MiiEditCharInfo edit_char_info{
            .mii_info{char_info},
        };

        MiiEditOutputForCharInfoEditing(MiiEditResult::Success, edit_char_info);
        break;
    }
    case MiiEditAppletMode::EditMii:
    {
        const MiiEditCharInfo edit_char_info{
            .mii_info{applet_input_v4.char_info.mii_info},
        };

        MiiEditOutputForCharInfoEditing(MiiEditResult::Success, edit_char_info);
        break;
    }
    default:
        UNIMPLEMENTED_MSG("Unknown MiiEditAppletMode={}", applet_input_common.applet_mode);

        MiiEditOutput(MiiEditResult::Success, 0);
        break;
    }
}

void MiiEdit::MiiEditOutput(MiiEditResult result, int32_t index)
{
    const MiiEditAppletOutput applet_output{
        .result{result},
        .index{index},
    };

    LOG_INFO(Input, "called, result={}, index={}", result, index);

    std::vector<uint8_t> out_data(sizeof(MiiEditAppletOutput));
    std::memcpy(out_data.data(), &applet_output, sizeof(MiiEditAppletOutput));

    is_complete = true;

    PushOutData(std::make_shared<IStorage>(system, std::move(out_data)));
    Exit();
}

void MiiEdit::MiiEditOutputForCharInfoEditing(MiiEditResult result, const MiiEditCharInfo & char_info)
{
    const MiiEditAppletOutputForCharInfoEditing applet_output{
        .result{result},
        .char_info{char_info},
    };

    std::vector<uint8_t> out_data(sizeof(MiiEditAppletOutputForCharInfoEditing));
    std::memcpy(out_data.data(), &applet_output, sizeof(MiiEditAppletOutputForCharInfoEditing));

    is_complete = true;

    PushOutData(std::make_shared<IStorage>(system, std::move(out_data)));
    Exit();
}

Result MiiEdit::RequestExit()
{
    frontend.Close();
    R_SUCCEED();
}

} // namespace Service::AM::Frontend