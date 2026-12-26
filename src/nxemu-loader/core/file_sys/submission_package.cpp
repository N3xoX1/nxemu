// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include <fmt/ostream.h>

#include "core/file_sys/content_archive.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/partition_filesystem.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/submission_package.h"
#include "core/loader/loader.h"
#include "common/hex_util.h"
#include "yuzu_common/common_types.h"
#include "yuzu_common/logging/log.h"

namespace FileSys
{

NSP::NSP(VirtualFile file_, uint64_t title_id_, std::size_t program_index_, uint64_t content_filter_base_id_) :
    file(std::move(file_)), expected_program_id(title_id_),
    program_index(program_index_), content_filter_base_id(content_filter_base_id_),
    status{LoaderResultStatus::Success},
    pfs(std::make_shared<PartitionFilesystem>(file))
{
    if (pfs->GetStatus() != LoaderResultStatus::Success)
    {
        status = pfs->GetStatus();
        return;
    }

    const std::vector<VirtualFile> files = pfs->GetFiles();
    if (IsDirectoryExeFS(pfs))
    {
        extracted = true;
        InitializeExeFSAndRomFS(files);
        return;
    }
    ReadNCAs(files);
}

NSP::~NSP() = default;

LoaderResultStatus NSP::GetStatus() const
{
    return status;
}

LoaderResultStatus NSP::GetProgramStatus() const
{
    if (IsExtractedType() && GetExeFS() != nullptr && FileSys::IsDirectoryExeFS(GetExeFS()))
    {
        return LoaderResultStatus::Success;
    }

    const std::map<uint64_t, LoaderResultStatus>::const_iterator iter = program_status.find(GetProgramTitleID());
    if (iter == program_status.end())
    {
        return LoaderResultStatus::ErrorNSPMissingProgramNCA;    
    }
    return iter->second;
}

uint64_t NSP::GetProgramTitleID() const
{
    if (IsExtractedType())
    {
        return GetExtractedTitleID() + program_index;
    }

    uint64_t program_id = expected_program_id;
    if (program_id == 0)
    {
        // A cartridge can hold several applications: the console lists its first one first
        if (program_status.contains(first_application_id))
        {
            program_id = first_application_id;
        }
        else if (!program_status.empty())
        {
            program_id = program_status.begin()->first;
        }
    }

    program_id = program_id + program_index;
    if (program_status.find(program_id) != program_status.end())
    {
        return program_id;
    }

    const std::vector<uint64_t> ids = GetProgramTitleIDs();
    const std::vector<uint64_t>::const_iterator iter = std::find_if(ids.begin(), ids.end(), [](uint64_t tid) { return (tid & 0x800) == 0; });
    return iter == ids.end() ? 0 : *iter;
}

uint64_t NSP::GetExtractedTitleID() const
{
    if (GetExeFS() == nullptr || !IsDirectoryExeFS(GetExeFS()))
    {
        return 0;
    }

    ProgramMetadata meta;
    if (meta.Load(GetExeFS()->GetFile("main.npdm")) == LoaderResultStatus::Success)
    {
        return meta.GetTitleID();
    }
    else
    {
        return 0;
    }
}

std::vector<uint64_t> NSP::GetProgramTitleIDs() const
{
    if (IsExtractedType())
    {
        return {GetExtractedTitleID()};
    }

    std::vector<uint64_t> out{program_ids.cbegin(), program_ids.cend()};
    return out;
}

u32 NSP::GetTitleVersion(uint64_t title_id) const
{
    const std::map<uint64_t, u32>::const_iterator it = title_versions.find(title_id);
    return it == title_versions.end() ? 0 : it->second;
}

bool NSP::IsExtractedType() const
{
    return extracted;
}

VirtualFile NSP::GetRomFS() const
{
    return romfs;
}

VirtualDir NSP::GetExeFS() const
{
    return exefs;
}

std::vector<std::shared_ptr<NCA>> NSP::GetNCAsCollapsed() const
{
    if (extracted)
    {
        LOG_WARNING(Service_FS, "called on an NSP that is of type extracted.");    
    }
    std::vector<std::shared_ptr<NCA>> out;
    for (const NcaCollection::value_type & map : ncas)
    {
        for (const TitleNcaMap::value_type & inner_map : map.second)
            out.push_back(inner_map.second);
    }
    return out;
}

std::multimap<uint64_t, std::shared_ptr<NCA>> NSP::GetNCAsByTitleID() const
{
    if (extracted)
        LOG_WARNING(Service_FS, "called on an NSP that is of type extracted.");
    std::multimap<uint64_t, std::shared_ptr<NCA>> out;
    for (const NcaCollection::value_type & map : ncas)
    {
        for (const TitleNcaMap::value_type & inner_map : map.second)
            out.emplace(map.first, inner_map.second);
    }
    return out;
}

NSP::NcaCollection NSP::GetNCAs() const
{
    return ncas;
}

std::shared_ptr<NCA> NSP::GetNCA(uint64_t title_id, LoaderContentRecordType type, LoaderTitleType title_type) const
{
    if (extracted)
    {
        LOG_WARNING(Service_FS, "called on an NSP that is of type extracted.");
    }

    const NcaCollection::const_iterator title_id_iter = ncas.find(title_id);
    if (title_id_iter == ncas.end())
    {
        return nullptr;
    }

    const TitleNcaMap::const_iterator type_iter = title_id_iter->second.find({title_type, type});
    if (type_iter == title_id_iter->second.end())
    {
        return nullptr;
    }
    return type_iter->second;
}

VirtualFile NSP::GetNCAFile(uint64_t title_id, LoaderContentRecordType type, LoaderTitleType title_type) const
{
    if (extracted)
    {
        LOG_WARNING(Service_FS, "called on an NSP that is of type extracted.");
    }
    const std::shared_ptr<NCA> nca = GetNCA(title_id, type, title_type);
    if (nca != nullptr)
    {
        return nca->BaseFile();
    }
    return nullptr;
}

std::vector<VirtualFile> NSP::GetFiles() const
{
    return pfs->GetFiles();
}

std::vector<VirtualDir> NSP::GetSubdirectories() const
{
    return pfs->GetSubdirectories();
}

std::string NSP::GetName() const
{
    return file->GetName();
}

VirtualDir NSP::GetParentDirectory() const
{
    return file->GetContainingDirectory();
}

void NSP::InitializeExeFSAndRomFS(const std::vector<VirtualFile> & files)
{
    exefs = pfs;

    const std::vector<VirtualFile>::const_iterator iter = std::find_if(files.begin(), files.end(), [](const VirtualFile & entry) {
        return entry->GetName().rfind(".romfs") != std::string::npos;
    });

    if (iter == files.end())
    {
        return;
    }

    romfs = *iter;
}

void NSP::ReadNCAs(const std::vector<VirtualFile> & files)
{
    for (const VirtualFile & outer_file : files)
    {
        if (outer_file->GetName().size() < 9 ||
            outer_file->GetName().substr(outer_file->GetName().size() - 9) != ".cnmt.nca")
        {
            continue;
        }

        const std::shared_ptr<NCA> nca = std::make_shared<NCA>(outer_file);
        // A failed NCA header read leaves the reader uninitialized; asking it
        // for a title ID or content type would assert.
        if (nca->GetStatus() != LoaderResultStatus::Success || nca->GetSubdirectories().empty())
        {
            continue;
        }

        const VirtualDir section0 = nca->GetSubdirectories()[0];

        for (const VirtualFile & inner_file : section0->GetFiles())
        {
            if (inner_file->GetExtension() != "cnmt")
            {
                continue;
            }

            const CNMT cnmt(inner_file);

            // Add-on discovery only needs titles belonging to the selected game.
            // Avoid opening every content NCA in unrelated packages.
            if (content_filter_base_id != 0 && GetBaseTitleID(cnmt.GetTitleID()) != content_filter_base_id)
            {
                continue;
            }

            if (first_application_id == 0 && cnmt.GetType() == LoaderTitleType::Application)
            {
                first_application_id = cnmt.GetTitleID();
            }
            title_versions[cnmt.GetTitleID()] = cnmt.GetTitleVersion();
            ncas[cnmt.GetTitleID()][{cnmt.GetType(), LoaderContentRecordType::Meta}] = nca;

            for (const ContentRecord & rec : cnmt.GetContentRecords())
            {
                const std::string id_string = Common::HexToString(rec.nca_id, false);
                VirtualFile next_file = pfs->GetFile(fmt::format("{}.nca", id_string));

                if (next_file == nullptr)
                {
                    if (rec.type != LoaderContentRecordType::DeltaFragment)
                    {
                        LOG_WARNING(Service_FS, "NCA with ID {}.nca is listed in content metadata, but cannot be found in PFS. NSP appears to be corrupted.", id_string);
                    }

                    continue;
                }

                std::shared_ptr<NCA> next_nca = std::make_shared<NCA>(std::move(next_file));

                if (next_nca->GetStatus() == LoaderResultStatus::ErrorBadNCAHeader &&
                    !next_nca->HasRomFSSectionReadFailure())
                {
                    LOG_WARNING(Service_FS, "NCA {} has an invalid header", id_string);
                    continue;
                }

                if (next_nca->GetType() == NCAContentType::Program)
                {
                    program_status[next_nca->GetTitleId()] = next_nca->GetStatus();
                    program_ids.insert(next_nca->GetTitleId() & 0xFFFFFFFFFFFFF000);
                }

                // Retain a program whose filesystem could not be opened so the
                // loader can try the installed update's standalone ExeFS.
                const bool may_use_update_exefs =
                    next_nca->HasRomFSSectionReadFailure() &&
                    next_nca->GetType() == NCAContentType::Program &&
                    next_nca->GetExeFS() == nullptr;
                if (next_nca->GetStatus() != LoaderResultStatus::Success &&
                    next_nca->GetStatus() != LoaderResultStatus::ErrorMissingBKTRBaseRomFS &&
                    !may_use_update_exefs)
                {
                    continue;
                }

                // If the last 3 hexadecimal digits of the CNMT TitleID is 0x800 or is missing the
                // BKTRBaseRomFS, this is an update NCA. Otherwise, this is a base NCA.
                if ((cnmt.GetTitleID() & 0x800) != 0 ||
                    next_nca->GetStatus() == LoaderResultStatus::ErrorMissingBKTRBaseRomFS)
                {
                    // If the last 3 hexadecimal digits of the NCA's TitleID is between 0x1 and
                    // 0x7FF, this is a multi-program update NCA. Otherwise, this is a regular
                    // update NCA.
                    if ((next_nca->GetTitleId() & 0x7FF) != 0)
                    {
                        ncas[next_nca->GetTitleId()][{cnmt.GetType(), rec.type}] = std::move(next_nca);
                    }
                    else
                    {
                        // Fix for Bayonetta Origins in Bayonetta 3 and external content
                        // where multiple update NCAs exist for the same title and type.
                        TitleNcaMap & target_map = ncas[cnmt.GetTitleID()];
                        TitleNcaMap::iterator existing = target_map.find({cnmt.GetType(), rec.type});

                        if (existing != target_map.end() &&
                            rec.type == LoaderContentRecordType::Program)
                        {
                            continue;
                        }
                        ncas[cnmt.GetTitleID()][{cnmt.GetType(), rec.type}] = std::move(next_nca);
                    }
                }
                else
                {
                    ncas[next_nca->GetTitleId()][{cnmt.GetType(), rec.type}] = std::move(next_nca);
                }
            }

            break;
        }
    }
}
} // namespace FileSys
