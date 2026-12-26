// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <vector>

#include <cstdint>
#include "core/core.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/filesystem.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/submission_package.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "core/loader/nca.h"
#include "core/loader/nsp.h"
#include "system_loader.h"

namespace Loader {

AppLoader_NSP::AppLoader_NSP(FileSys::VirtualFile file_,
                             const FileSystemController& fsc,
                             const FileSys::ContentProvider& content_provider, uint64_t program_id,
                             std::size_t program_index)
    : AppLoader(file_), nsp(std::make_unique<FileSys::NSP>(file_, program_id, program_index)) {

    if (nsp->GetStatus() != LoaderResultStatus::Success) {
        return;
    }

    if (nsp->IsExtractedType()) {
        secondary_loader = std::make_unique<AppLoader_DeconstructedRomDirectory>(
            nsp->GetExeFS(), false, file->GetName() == "hbl.nsp");
    } else {
        const FileSys::VirtualFile program_file =
            nsp->GetNCAFile(nsp->GetProgramTitleID(), LoaderContentRecordType::Program);
        if (program_file != nullptr) {
            secondary_loader = std::make_unique<AppLoader_NCA>(program_file);
        }

        const std::shared_ptr<FileSys::NCA> control_nca =
            nsp->GetNCA(nsp->GetProgramTitleID(), LoaderContentRecordType::Control);
        if (control_nca != nullptr && control_nca->GetStatus() == LoaderResultStatus::Success) {
            std::tie(nacp_file, icon_file) = [this, &content_provider, &control_nca, &fsc] {
                const FileSys::PatchManager pm{nsp->GetProgramTitleID(), fsc, content_provider};
                return pm.ParseControlNCA(*control_nca);
            }();
        }
    }
}

AppLoader_NSP::~AppLoader_NSP() = default;

LoaderFileType AppLoader_NSP::IdentifyType(const FileSys::VirtualFile & nsp_file)
{
    const FileSys::NSP nsp(nsp_file);

    if (nsp.GetStatus() == LoaderResultStatus::Success)
    {
        // Extracted Type case
        if (nsp.IsExtractedType() && nsp.GetExeFS() != nullptr && FileSys::IsDirectoryExeFS(nsp.GetExeFS()))
        {
            return LoaderFileType::NSP;
        }

        // Non-Extracted Type case
        const uint64_t program_id = nsp.GetProgramTitleID();
        const std::shared_ptr<FileSys::NCA> program_nca = nsp.GetNCA(program_id, LoaderContentRecordType::Program);
        const bool usable_program = !nsp.IsExtractedType() && program_nca != nullptr &&
            ((program_nca->GetStatus() == LoaderResultStatus::Success &&
              program_nca->GetType() == FileSys::NCAContentType::Program) ||
             (program_nca->HasRomFSSectionReadFailure() &&
              program_nca->GetType() == FileSys::NCAContentType::Program &&
              program_nca->GetExeFS() == nullptr));
        if (usable_program)
        {
            return LoaderFileType::NSP;
        }
    }
    return LoaderFileType::Error;
}

AppLoader_NSP::LoadResult AppLoader_NSP::Load(Systemloader & loader, ISystemModules & systemModules)
{
    if (is_loaded)
    {
        return {LoaderResultStatus::ErrorAlreadyLoaded, {}};
    }

    const uint64_t title_id = nsp->GetProgramTitleID();

    if (!nsp->IsExtractedType() && title_id == 0)
    {
        return {LoaderResultStatus::ErrorNSPMissingProgramNCA, {}};
    }

    const LoaderResultStatus nsp_status = nsp->GetStatus();
    if (nsp_status != LoaderResultStatus::Success)
    {
        return {nsp_status, {}};
    }

    const LoaderResultStatus nsp_program_status = nsp->GetProgramStatus();
    const std::shared_ptr<FileSys::NCA> program_nca = nsp->IsExtractedType() ? nullptr :
        nsp->GetNCA(title_id, LoaderContentRecordType::Program);
    const bool use_enabled_update_exefs =
        nsp_program_status == LoaderResultStatus::ErrorBadNCAHeader && program_nca != nullptr &&
        program_nca->HasRomFSSectionReadFailure() &&
        program_nca->GetType() == FileSys::NCAContentType::Program &&
        program_nca->GetExeFS() == nullptr;
    if (nsp_program_status != LoaderResultStatus::Success && !use_enabled_update_exefs)
    {
        return {nsp_program_status, {}};
    }

    if (!nsp->IsExtractedType() && nsp->GetNCA(title_id, LoaderContentRecordType::Program) == nullptr)
    {
        return {LoaderResultStatus::ErrorNSPMissingProgramNCA, {}};
    }

    if (!secondary_loader)
    {
        return {LoaderResultStatus::ErrorNSPMissingProgramNCA, {}};
    }

    const uint32_t update_version = nsp->GetTitleVersion(FileSys::GetUpdateTitleID(title_id));
    FileSys::VirtualFile update_raw;
    if (!nsp->IsExtractedType() && ReadUpdateRaw(update_raw) == LoaderResultStatus::Success)
    {
        static_cast<AppLoader_NCA*>(secondary_loader.get())->SetPackedUpdate(update_raw, update_version);
    }

    const AppLoader::LoadResult result = secondary_loader->Load(loader, systemModules);
    if (result.first != LoaderResultStatus::Success)
    {
        return result;
    }

    if (nsp->IsExtractedType())
    {
        UNIMPLEMENTED();
    }

    if (update_raw != nullptr)
    {
        loader.GetFileSystemController().SetPackedUpdate(result.second->process_id, std::move(update_raw), update_version);
    }

    is_loaded = true;
    return result;
}

LoaderResultStatus AppLoader_NSP::VerifyIntegrity(std::function<bool(size_t, size_t)> progress_callback)
{
    // Extracted-type NSPs can't be verified.
    if (nsp->IsExtractedType())
    {
        return LoaderResultStatus::ErrorIntegrityVerificationNotImplemented;
    }

    const std::vector<std::shared_ptr<FileSys::NCA>> ncas = nsp->GetNCAsCollapsed();

    size_t total_size = 0;
    size_t processed_size = 0;

    // Loop over NCAs, collecting the total size to verify.
    for (const std::shared_ptr<FileSys::NCA>& nca : ncas)
    {
        total_size += nca->BaseFile()->GetSize();
    }

    // Loop over NCAs again, verifying each.
    for (const std::shared_ptr<FileSys::NCA>& nca : ncas)
    {
        AppLoader_NCA loader_nca(nca->BaseFile());

        const auto NcaProgressCallback = [&](size_t nca_processed_size, size_t nca_total_size)
        {
            return progress_callback(processed_size + nca_processed_size, total_size);
        };

        const LoaderResultStatus verification_result = loader_nca.VerifyIntegrity(NcaProgressCallback);
        if (verification_result != LoaderResultStatus::Success)
        {
            return verification_result;
        }

        processed_size += nca->BaseFile()->GetSize();
    }

    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NSP::ReadRomFS(FileSys::VirtualFile& out_file)
{
    return secondary_loader->ReadRomFS(out_file);
}

LoaderResultStatus AppLoader_NSP::ReadUpdateRaw(FileSys::VirtualFile& out_file)
{
    if (nsp->IsExtractedType())
    {
        return LoaderResultStatus::ErrorNoPackedUpdate;
    }

    const FileSys::VirtualFile read = nsp->GetNCAFile(FileSys::GetUpdateTitleID(nsp->GetProgramTitleID()), LoaderContentRecordType::Program, LoaderTitleType::Update);

    if (read == nullptr)
    {
        return LoaderResultStatus::ErrorNoPackedUpdate;
    }

    const std::shared_ptr<FileSys::NCA> nca_test = std::make_shared<FileSys::NCA>(read);
    if (nca_test->GetStatus() != LoaderResultStatus::ErrorMissingBKTRBaseRomFS &&
        nca_test->GetStatus() != LoaderResultStatus::Success)
    {
        return nca_test->GetStatus();
    }

    out_file = read;
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NSP::ReadProgramId(uint64_t& out_program_id)
{
    out_program_id = nsp->GetProgramTitleID();
    if (out_program_id == 0)
    {
        return LoaderResultStatus::ErrorNotInitialized;
    }
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NSP::ReadProgramIds(uint64_t * buffer, uint32_t * count)
{
    if (count == nullptr)
    {
        return LoaderResultStatus::ErrorNotImplemented;
    }
    std::vector<uint64_t> program_ids = nsp->GetProgramTitleIDs();
    const uint32_t required_count = (uint32_t)program_ids.size();

    if (buffer != nullptr && *count < required_count)
    {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    *count = required_count;
    if (buffer == nullptr)
    {
        return LoaderResultStatus::Success;
    }
    std::memcpy(buffer, program_ids.data(), program_ids.size() * sizeof(uint64_t));
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NSP::ReadIcon(uint8_t * buffer, uint32_t * bufferSize)
{
    if (icon_file == nullptr)
    {
        return LoaderResultStatus::ErrorNoControl;
    }

    if (bufferSize == nullptr)
    {
        return LoaderResultStatus::ErrorNotImplemented;
    }
    std::vector<uint8_t> icon = icon_file->ReadAllBytes();
    if (buffer != nullptr && *bufferSize < (uint32_t)icon.size())
    {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    *bufferSize = (uint32_t)icon.size();
    if (buffer == nullptr)
    {
        return LoaderResultStatus::Success;
    }
    std::memcpy(buffer, icon.data(), icon.size());
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NSP::ReadTitle(char * buffer, uint32_t * bufferSize)
{
    if (nacp_file == nullptr)
    {
        return LoaderResultStatus::ErrorNoControl;
    }
    if (bufferSize == nullptr)
    {
        return LoaderResultStatus::ErrorNotImplemented;
    }
    std::string title = nacp_file->GetApplicationName();
    if (buffer != nullptr && *bufferSize < (uint32_t)title.size())
    {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    *bufferSize = (uint32_t)title.size();
    if (buffer == nullptr)
    {
        return LoaderResultStatus::Success;
    }
    std::memcpy(buffer, title.data(), title.size());
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NSP::ReadControlData(FileSys::NACP& nacp)
{
    if (nacp_file == nullptr)
    {
        return LoaderResultStatus::ErrorNoControl;
    }

    nacp = *nacp_file;
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_NSP::ReadManualRomFS(FileSys::VirtualFile& out_file)
{
    UNIMPLEMENTED();
    return LoaderResultStatus::ErrorNoRomFS;
}

LoaderResultStatus AppLoader_NSP::ReadBanner(std::vector<uint8_t>& buffer)
{
    return secondary_loader->ReadBanner(buffer);
}

LoaderResultStatus AppLoader_NSP::ReadLogo(std::vector<uint8_t>& buffer)
{
    return secondary_loader->ReadLogo(buffer);
}

LoaderResultStatus AppLoader_NSP::ReadNSOModules(Modules& modules)
{
    return secondary_loader->ReadNSOModules(modules);
}

} // namespace Loader
