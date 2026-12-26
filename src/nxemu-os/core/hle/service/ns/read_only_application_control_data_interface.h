// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/ns/language.h"
#include "core/hle/service/ns/ns_types.h"
#include "core/hle/service/service.h"

namespace Service::NS {

class IReadOnlyApplicationControlDataInterface final
    : public ServiceFramework<IReadOnlyApplicationControlDataInterface> {
public:
    explicit IReadOnlyApplicationControlDataInterface(Core::System& system_);
    ~IReadOnlyApplicationControlDataInterface() override;
    void GetApplicationControlDataRequest(HLERequestContext& ctx);
    void GetApplicationControlData3Request(HLERequestContext& ctx);

public:
    Result GetApplicationControlData(OutBuffer<BufferAttr_HipcMapAlias> out_buffer,
                                     Out<uint32_t> out_actual_size,
                                     ApplicationControlSource application_control_source,
                                     uint64_t application_id);
    Result GetApplicationDesiredLanguage(Out<ApplicationLanguage> out_desired_language,
                                         uint32_t supported_languages);
    Result ConvertApplicationLanguageToLanguageCode(Out<uint64_t> out_language_code,
                                                    ApplicationLanguage application_language);
    Result GetApplicationControlData3(OutBuffer<BufferAttr_HipcMapAlias> out_buffer,
                                     Out<uint32_t> out_flags_a, Out<uint32_t> out_flags_b,
                                     Out<uint32_t> out_actual_size,
                                     ApplicationControlSource application_control_source,
                                     uint8_t resize_icon, uint8_t control_data_index, uint64_t application_id);
private:
    void ReplyApplicationControlData(HLERequestContext& ctx, bool modern);
};

} // namespace Service::NS
