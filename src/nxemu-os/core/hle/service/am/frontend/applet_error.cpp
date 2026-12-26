// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/am/frontend/applet_error.h"
#include "core/core.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/service/storage.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/string_util.h"
#include "yuzu_common/assert_format.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>

namespace Service::AM::Frontend
{

struct ErrorCode
{
    uint32_t error_category{};
    uint32_t error_number{};

    // The category (2000 + module) is the low word, the number the high one.
    static constexpr ErrorCode FromU64(uint64_t error_code)
    {
        return {
            .error_category{static_cast<uint32_t>(error_code & 0xFFFFFFFF)},
            .error_number{static_cast<uint32_t>(error_code >> 32)},
        };
    }

    static constexpr ErrorCode FromResult(Result result)
    {
        return {
            .error_category{2000 + static_cast<uint32_t>(result.GetModule())},
            .error_number{result.GetDescription()},
        };
    }
};
static_assert(sizeof(ErrorCode) == 0x8, "ErrorCode has incorrect size.");

#pragma pack(push, 4)
struct ShowError
{
    uint8_t mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(4);
    bool use_64bit_error_code;
    INSERT_PADDING_BYTES_NOINIT(1);
    uint64_t error_code_64;
    uint32_t error_code_32;
};
static_assert(sizeof(ShowError) == 0x14, "ShowError has incorrect size.");
#pragma pack(pop)

struct ShowErrorRecord
{
    uint8_t mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    uint64_t error_code_64;
    uint64_t posix_time;
};
static_assert(sizeof(ShowErrorRecord) == 0x18, "ShowErrorRecord has incorrect size.");

// A parental control error: the header, then a 32-bit result.
struct ShowErrorPctl
{
    uint8_t mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    uint32_t result;
};
static_assert(sizeof(ShowErrorPctl) == 0xC, "ShowErrorPctl has incorrect size.");

struct SystemErrorArg
{
    uint8_t mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    uint64_t error_code_64;
    std::array<char, 8> language_code;
    std::array<char, 0x800> main_text;
    std::array<char, 0x800> detail_text;
};
static_assert(sizeof(SystemErrorArg) == 0x1018, "SystemErrorArg has incorrect size.");

struct ApplicationErrorArg
{
    uint8_t mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    uint32_t error_code;
    std::array<char, 8> language_code;
    std::array<char, 0x800> main_text;
    std::array<char, 0x800> detail_text;
};
static_assert(sizeof(ApplicationErrorArg) == 0x1014, "ApplicationErrorArg has incorrect size.");

union Error::ErrorArguments
{
    ShowError error;
    ShowErrorPctl error_pctl;
    ShowErrorRecord error_record;
    SystemErrorArg system_error;
    ApplicationErrorArg application_error;
    std::array<uint8_t, 0x1018> raw{};
};

namespace
{
// A short argument leaves the rest of the variable zeroed: the union starts zeroed.
template <typename T>
void CopyArgumentData(const std::vector<uint8_t> & data, T & variable)
{
    if (data.size() < sizeof(T))
    {
        LOG_WARNING(Service_AM, "Error applet argument has {} bytes, {} expected", data.size(), sizeof(T));
    }
    std::memcpy(&variable, data.data(), (std::min)(data.size(), sizeof(T)));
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
    if (storage == nullptr)
    {
        LOG_ERROR(Service_AM, "Error applet started without an argument");
        mode = ErrorAppletMode::Invalid;
        return;
    }
    const std::vector<uint8_t> data = storage->GetData();
    if (data.empty())
    {
        LOG_ERROR(Service_AM, "Error applet started with an empty argument");
        mode = ErrorAppletMode::Invalid;
        return;
    }
    std::memcpy(&mode, data.data(), sizeof(ErrorAppletMode));

    ErrorCode code{};
    switch (mode)
    {
    case ErrorAppletMode::ShowError:
        CopyArgumentData(data, args->error);
        code = args->error.use_64bit_error_code ? ErrorCode::FromU64(args->error.error_code_64)
                                                : ErrorCode::FromResult(Result(args->error.error_code_32));
        break;
    case ErrorAppletMode::ShowSystemError:
        CopyArgumentData(data, args->system_error);
        code = ErrorCode::FromU64(args->system_error.error_code_64);
        break;
    case ErrorAppletMode::ShowApplicationError:
        // A decimal number of the game's own, not a result: it shows alone.
        CopyArgumentData(data, args->application_error);
        code = {.error_category = 0, .error_number = args->application_error.error_code};
        break;
    case ErrorAppletMode::ShowErrorPctl:
        CopyArgumentData(data, args->error_pctl);
        code = ErrorCode::FromResult(Result(args->error_pctl.result));
        break;
    case ErrorAppletMode::ShowErrorRecord:
        CopyArgumentData(data, args->error_record);
        code = ErrorCode::FromU64(args->error_record.error_code_64);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented LibAppletError mode={:02X}!", mode);
        break;
    }
    error_category = code.error_category;
    error_number = code.error_number;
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
    case ErrorAppletMode::ShowErrorPctl:
        frontend.ShowError(error_category, error_number, this, ErrorFinished);
        break;
    case ErrorAppletMode::ShowSystemError:
    case ErrorAppletMode::ShowApplicationError:
    {
        const bool is_system = mode == ErrorAppletMode::ShowSystemError;
        const std::array<char, 0x800> & main_text = is_system ? args->system_error.main_text : args->application_error.main_text;
        const std::array<char, 0x800> & detail_text = is_system ? args->system_error.detail_text : args->application_error.detail_text;
        // A text that fills its array has no NUL: the view is bounded by the array.
        const std::string main_text_string =
            Common::StringFromFixedZeroTerminatedBuffer(std::string_view(main_text.data(), main_text.size()), main_text.size());
        const std::string detail_text_string =
            Common::StringFromFixedZeroTerminatedBuffer(std::string_view(detail_text.data(), detail_text.size()), detail_text.size());
        frontend.ShowCustomErrorText(error_category, error_number, main_text_string.c_str(), detail_text_string.c_str(), this, ErrorFinished);
        break;
    }
    case ErrorAppletMode::ShowErrorRecord:
        frontend.ShowErrorWithTimestamp(error_category, error_number, static_cast<int64_t>(args->error_record.posix_time), this, ErrorFinished);
        break;
    default:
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
    // The reply: version, then a status that is 0 on success.
    PushOutData(std::make_shared<IStorage>(system, std::vector<uint8_t>(2)));
    Exit();
}

Result Error::RequestExit()
{
    frontend.Close();
    R_SUCCEED();
}

} // namespace Service::AM::Frontend