// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/am/frontend/applet_error.h"
#include "core/core.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/service/storage.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/string_util.h"
#include "yuzu_common/yuzu_assert.h"
#include <array>
#include <cstring>

namespace Service::AM::Frontend
{

struct ErrorCode
{
    u32 error_category{};
    u32 error_number{};

    // The category (2000 + module) is the low word, the number the high one.
    static constexpr ErrorCode FromU64(u64 error_code)
    {
        return {
            .error_category{static_cast<u32>(error_code & 0xFFFFFFFF)},
            .error_number{static_cast<u32>(error_code >> 32)},
        };
    }

    static constexpr ErrorCode FromResult(Result result)
    {
        return {
            .error_category{2000 + static_cast<u32>(result.GetModule())},
            .error_number{result.GetDescription()},
        };
    }

    constexpr Result ToResult() const
    {
        return Result{static_cast<ErrorModule>(error_category - 2000), error_number};
    }
};
static_assert(sizeof(ErrorCode) == 0x8, "ErrorCode has incorrect size.");

#pragma pack(push, 4)
struct ShowError
{
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(4);
    bool use_64bit_error_code;
    INSERT_PADDING_BYTES_NOINIT(1);
    u64 error_code_64;
    u32 error_code_32;
};
static_assert(sizeof(ShowError) == 0x14, "ShowError has incorrect size.");
#pragma pack(pop)

struct ShowErrorRecord
{
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    u64 error_code_64;
    u64 posix_time;
};
static_assert(sizeof(ShowErrorRecord) == 0x18, "ShowErrorRecord has incorrect size.");

struct SystemErrorArg
{
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    u64 error_code_64;
    std::array<char, 8> language_code;
    std::array<char, 0x800> main_text;
    std::array<char, 0x800> detail_text;
};
static_assert(sizeof(SystemErrorArg) == 0x1018, "SystemErrorArg has incorrect size.");

struct ApplicationErrorArg
{
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    u32 error_code;
    std::array<char, 8> language_code;
    std::array<char, 0x800> main_text;
    std::array<char, 0x800> detail_text;
};
static_assert(sizeof(ApplicationErrorArg) == 0x1014, "ApplicationErrorArg has incorrect size.");

union Error::ErrorArguments
{
    ShowError error;
    ShowErrorRecord error_record;
    SystemErrorArg system_error;
    ApplicationErrorArg application_error;
    std::array<u8, 0x1018> raw{};
};

namespace
{
template <typename T>
void CopyArgumentData(const std::vector<u8> & data, T & variable)
{
    ASSERT(data.size() >= sizeof(T));
    std::memcpy(&variable, data.data(), sizeof(T));
}

Result Decode64BitError(u64 error)
{
    return ErrorCode::FromU64(error).ToResult();
}

void CALL ErrorFinished(void * user_data)
{
    static_cast<Error *>(user_data)->DisplayCompleted();
}

} // Anonymous namespace

Error::Error(Core::System & system_, std::shared_ptr<Applet> applet_, LibraryAppletMode applet_mode_, IErrorApplet & frontend_) :
    FrontendApplet{system_, applet_, applet_mode_},
    frontend{frontend_}
{
}

Error::~Error() = default;

void Error::Initialize()
{
    FrontendApplet::Initialize();
    args = std::make_unique<ErrorArguments>();
    complete = false;

    const std::shared_ptr<IStorage> storage = PopInData();
    ASSERT(storage != nullptr);
    const auto data = storage->GetData();

    ASSERT(!data.empty());
    std::memcpy(&mode, data.data(), sizeof(ErrorAppletMode));

    switch (mode)
    {
    case ErrorAppletMode::ShowError:
        CopyArgumentData(data, args->error);
        if (args->error.use_64bit_error_code)
        {
            error_code = Decode64BitError(args->error.error_code_64);
        }
        else
        {
            error_code = Result(args->error.error_code_32);
        }
        break;
    case ErrorAppletMode::ShowSystemError:
        CopyArgumentData(data, args->system_error);
        error_code = Result(Decode64BitError(args->system_error.error_code_64));
        break;
    case ErrorAppletMode::ShowApplicationError:
        CopyArgumentData(data, args->application_error);
        error_code = Result(args->application_error.error_code);
        break;
    case ErrorAppletMode::ShowErrorPctl:
        CopyArgumentData(data, args->error_record);
        error_code = Decode64BitError(args->error_record.error_code_64);
        break;
    case ErrorAppletMode::ShowErrorRecord:
        CopyArgumentData(data, args->error_record);
        error_code = Decode64BitError(args->error_record.error_code_64);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented LibAppletError mode={:02X}!", mode);
        break;
    }
}

Result Error::GetStatus() const
{
    return ResultSuccess;
}

void Error::ExecuteInteractive()
{
    ASSERT_MSG(false, "Unexpected interactive applet data!");
}

void Error::Execute()
{
    if (complete)
    {
        return;
    }

    switch (mode)
    {
    case ErrorAppletMode::ShowError:
        frontend.ShowError(error_code.raw, this, ErrorFinished);
        break;
    case ErrorAppletMode::ShowSystemError:
    case ErrorAppletMode::ShowApplicationError:
    {
        const bool is_system = mode == ErrorAppletMode::ShowSystemError;
        const std::array<char, 0x800> & main_text = is_system ? args->system_error.main_text : args->application_error.main_text;
        const std::array<char, 0x800> & detail_text = is_system ? args->system_error.detail_text : args->application_error.detail_text;
        const std::string main_text_string = Common::StringFromFixedZeroTerminatedBuffer(main_text.data(), main_text.size());
        const std::string detail_text_string = Common::StringFromFixedZeroTerminatedBuffer(detail_text.data(), detail_text.size());
        frontend.ShowCustomErrorText(error_code.raw, main_text_string.c_str(), detail_text_string.c_str(), this, ErrorFinished);
        break;
    }
    case ErrorAppletMode::ShowErrorPctl:
    case ErrorAppletMode::ShowErrorRecord:
        frontend.ShowErrorWithTimestamp(error_code.raw, static_cast<int64_t>(args->error_record.posix_time), this, ErrorFinished);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented LibAppletError mode={:02X}!", mode);
        DisplayCompleted();
    }
}

void Error::DisplayCompleted()
{
    if (complete)
    {
        return;
    }
    complete = true;
    PushOutData(std::make_shared<IStorage>(system, std::vector<u8>(0x1000)));
    Exit();
}

Result Error::RequestExit()
{
    frontend.Close();
    R_SUCCEED();
}

} // namespace Service::AM::Frontend