// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>
#include "yuzu_common/concepts.h"
#include "yuzu_common/fs/path_util.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/string_util.h"
#include "yuzu_common/yuzu_assert.h"
#include "loader.h"
#include "core/file_sys/content_archive.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "core/loader/nca.h"
#include "core/loader/nro.h"
#include "core/loader/nsp.h"
#include "core/loader/nx.h"
#include "core/loader/xci.h"
#include "system_loader.h"

namespace Loader {

namespace {

template <Common::DerivedFrom<AppLoader> T>
std::optional<LoaderFileType> IdentifyFileLoader(FileSys::VirtualFile file)
{
    const LoaderFileType file_type = T::IdentifyType(file);
    if (file_type != LoaderFileType::Error)
    {
        return file_type;
    }
    return std::nullopt;
}

} // namespace

LoaderFileType IdentifyFile(FileSys::VirtualFile file)
{
    // A loose, decrypted ExeFS has no container magic. Only recognize its actual
    // 'main' executable, alongside main.npdm, to avoid mistaking arbitrary files
    // for deconstructed game images.
    if (file->GetName() == "main")
    {
        const FileSys::VirtualDir parent = file->GetContainingDirectory();
        if (parent != nullptr && FileSys::IsDirectoryExeFS(parent))
        {
            return LoaderFileType::DeconstructedRomDirectory;
        }
    }
    if (AppLoader_NX::IdentifyType(file)==LoaderFileType::NX) return LoaderFileType::NX;
    if (const std::optional<LoaderFileType> nro_type = IdentifyFileLoader<AppLoader_NRO>(file))
    {
        return *nro_type;
    }
    else if (const std::optional<LoaderFileType> nca_type = IdentifyFileLoader<AppLoader_NCA>(file))
    {
        return *nca_type;
    }
    else if (const std::optional<LoaderFileType> xci_type = IdentifyFileLoader<AppLoader_XCI>(file))
    {
        return *xci_type;
    }
    else if (const std::optional<LoaderFileType> nsp_type = IdentifyFileLoader<AppLoader_NSP>(file))
    {
        return *nsp_type;
    }
    else
    {
        // A DNSP may legitimately contain only update or add-on content.
        if (GuessFromFilename(file->GetName()) == LoaderFileType::NSP)
        {
            return LoaderFileType::Unknown;
        }
        UNIMPLEMENTED();
        return LoaderFileType::Unknown;
    }
}

LoaderFileType GuessFromFilename(const std::string & name)
{
    const std::string extension = Common::ToLower(std::string(Common::FS::GetExtensionFromFilename(name)));

    if (extension == "nx") return LoaderFileType::NX;
    if (extension == "nro")
    {
        return LoaderFileType::NRO;
    }
    if (extension == "nca")
    {
        return LoaderFileType::NCA;
    }
    if (extension == "dxci")
    {
        return LoaderFileType::XCI;
    }
    if (extension == "dnsp")
    {
        return LoaderFileType::NSP;
    }
    UNIMPLEMENTED();
    return LoaderFileType::Unknown;
}

std::string GetFileTypeString(LoaderFileType type)
{
    switch (type) {
    case LoaderFileType::NX: return "NX";
    case LoaderFileType::NRO:
        return "NRO";
    case LoaderFileType::NCA:
        return "NCA";
    case LoaderFileType::NSP:
        return "NSP";
    case LoaderFileType::XCI:
        return "XCI";
    case LoaderFileType::DeconstructedRomDirectory:
        return "DeconstructedRomDirectory";
    case LoaderFileType::Error:
        return "error";
    case LoaderFileType::Unknown:
        return "unknown";
    default:
        UNIMPLEMENTED();
        return "unknown";
    }
}

AppLoader::AppLoader(FileSys::VirtualFile file_) : file(std::move(file_)) {}
AppLoader::~AppLoader() = default;

/**
 * Get a loader for a file with a specific type
 * @param system The system context to use.
 * @param file   The file to retrieve the loader for
 * @param type   The file type
 * @param program_index Specifies the index within the container of the program to launch.
 * @return std::shared_ptr<AppLoader> a pointer to a loader object;  nullptr for unsupported type
 */
static std::shared_ptr<AppLoader> GetFileLoader(Systemloader & loader, FileSys::VirtualFile file, LoaderFileType type, uint64_t program_id, std::size_t program_index, std::string_view host_path)
{
    switch (type) {
    case LoaderFileType::NX:
        return std::make_shared<AppLoader_NX>(std::move(file),program_id,program_index,host_path);
    // NX NRO file format.
    case LoaderFileType::NRO:
        return std::make_shared<AppLoader_NRO>(std::move(file));
    // NX NCA (Nintendo Content Archive) file format.
    case LoaderFileType::NCA:
        return std::make_shared<AppLoader_NCA>(std::move(file));
    // NX XCI (nX Card Image) file format.
    case LoaderFileType::XCI:
        return std::make_shared<AppLoader_XCI>(std::move(file), loader.GetFileSystemController(), loader.GetContentProvider(), program_id, program_index);
    // NX NSP (Nintendo Submission Package) file format
    case LoaderFileType::NSP:
        return std::make_shared<AppLoader_NSP>(std::move(file), loader.GetFileSystemController(), loader.GetContentProvider(), program_id, program_index);
    case LoaderFileType::DeconstructedRomDirectory:
        return std::make_shared<AppLoader_DeconstructedRomDirectory>(std::move(file));
    case LoaderFileType::Error:
    case LoaderFileType::Unknown:
        return nullptr;
    default:
        UNIMPLEMENTED();
        return nullptr;
    }
}

std::shared_ptr<AppLoader> GetLoader(Systemloader & loader, FileSys::VirtualFile file, uint64_t program_id, std::size_t program_index, std::string_view host_path)
{
    if (!file)
    {
        return nullptr;
    }

    const LoaderFileType type = IdentifyFile(file);

    LOG_DEBUG(Loader, "Loading file {} as {}...", file->GetName(), GetFileTypeString(type));

    return GetFileLoader(loader, std::move(file), type, program_id, program_index,host_path);
}

} // namespace Loader
