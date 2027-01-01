// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/loader/deconstructed_rom_directory.h"
#include "core/core.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/filesystem.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/romfs_factory.h"
#include "core/loader/nso.h"
#include "loader_settings.h"
#include "module_common/log.h"
#include "system_loader.h"
#include "common/cityhash.h"
#include "common/interface_pointer.h"
#include "common/interface_pointer_def.h"
#include <cstring>
#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/operating_system.h>

using IPatchCollectionPtr = InterfacePtr<IPatchCollection>;
template class InterfacePtr<IPatchCollection>;

extern IModuleSettings * g_settings;

namespace {

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
               return std::tolower(x) == std::tolower(y);
           });
}

FileSys::VirtualDir FindRomFSDirectory(const FileSys::VirtualDir & parent)
{
    if (!parent)
    {
        return nullptr;
    }
    if (FileSys::VirtualDir dir = parent->GetSubdirectory("romfs"))
    {
        return dir;
    }
    for (const FileSys::VirtualDir & dir : parent->GetSubdirectories())
    {
        if (EqualsIgnoreCase(dir->GetName(), "romfs"))
        {
            return dir;
        }
    }
    return nullptr;
}

// Files next to an "exefs" folder belong to the same title (game/exefs + game/romfs,
// game/control.nacp). A flat ExeFS folder has no such parent: its parent is usually the
// game library, so never look there.
FileSys::VirtualDir TitleRootDirectory(const FileSys::VirtualDir & exefs)
{
    return exefs && EqualsIgnoreCase(exefs->GetName(), "exefs") ? exefs->GetParentDirectory() : nullptr;
}

// Only called when the game actually asks for its RomFS. A library scan must not walk
// an extracted game's potentially huge RomFS tree.
FileSys::VirtualFile FindLooseRomFS(const FileSys::VirtualDir & exefs)
{
    if (!exefs)
    {
        return nullptr;
    }
    for (const FileSys::VirtualFile & file : exefs->GetFiles())
    {
        if (EqualsIgnoreCase(file->GetExtension(), "romfs"))
        {
            return file;
        }
    }
    FileSys::VirtualDir romfs_dir = FindRomFSDirectory(exefs);
    if (!romfs_dir)
    {
        romfs_dir = FindRomFSDirectory(TitleRootDirectory(exefs));
    }
    return romfs_dir ? FileSys::CreateRomFS(std::move(romfs_dir)) : nullptr;
}

std::vector<FileSys::VirtualDir> FindSidecarDirectories(const FileSys::VirtualDir & exefs)
{
    std::vector<FileSys::VirtualDir> dirs;
    if (exefs)
    {
        dirs.push_back(exefs);
        if (FileSys::VirtualDir root = TitleRootDirectory(exefs))
        {
            dirs.push_back(std::move(root));
        }
    }
    return dirs;
}

template <size_t N>
void LogNvnFunctions(const std::array<const char *, N> & modules, const std::array<Loader::ModuleHooks, N> & hooks)
{
    std::chrono::microseconds elapsed{};
    const char * not_recognised = nullptr;
    bool scanned = false;
    bool found = false;
    for (size_t i = 0; i < N; i++)
    {
        if (!hooks[i].nvn_functions)
        {
            continue;
        }
        const Loader::NvnFunctionScanner::Result & result = *hooks[i].nvn_functions;
        scanned = true;
        elapsed += result.elapsed;
        if (result.status == Loader::NvnFunctionScanner::Status::NotRecognised)
        {
            not_recognised = modules[i];
        }
        if (result.status != Loader::NvnFunctionScanner::Status::Found)
        {
            continue;
        }
        found = true;
        LOG_INFO(Loader, "NVN {} in {}: {} functions, found in {:.1f} ms", result.version.empty() ? "of unknown version" : result.version,
                 modules[i], result.functions.size(), static_cast<double>(result.elapsed.count()) / 1000.0);
        for (const Loader::NvnFunctionScanner::Function & function : result.functions)
        {
            LOG_DEBUG(Loader, "{}+{:08x} {}", modules[i], function.image_offset, function.name);
        }
    }
    if (scanned && !found)
    {
        const double milliseconds = static_cast<double>(elapsed.count()) / 1000.0;
        if (not_recognised != nullptr)
        {
            LOG_INFO(Loader, "NVN in {} is not a version whose functions can be found ({:.1f} ms)", not_recognised, milliseconds);
        }
        else
        {
            LOG_INFO(Loader, "No NVN in the modules of this program ({:.1f} ms)", milliseconds);
        }
    }
}

template <size_t N>
void LogFunctionHooks(const Loader::FunctionHooks & wanted, const std::array<const char *, N> & modules, const std::array<Loader::ModuleHooks, N> & hooks)
{
    std::string missing;
    for (uint32_t hook = 0; hook < wanted.Count(); hook++)
    {
        bool found = false;
        for (size_t i = 0; i < N; i++)
        {
            const uint32_t places = hooks[i].plan ? hooks[i].plan->CountWritten(hook) : 0;
            if (places != 0)
            {
                LOG_INFO(Loader, "Hooked {} in {} ({} places)", wanted.Name(hook), modules[i], places);
                found = true;
            }
        }
        if (!found)
        {
            missing += (missing.empty() ? "" : ", ") + wanted.Name(hook);
        }
    }
    if (!missing.empty())
    {
        LOG_INFO(Loader, "Not hooked in this game: {}", missing);
    }
}

} // namespace

namespace Loader {

AppLoader_DeconstructedRomDirectory::AppLoader_DeconstructedRomDirectory(FileSys::VirtualFile file_, bool override_update_) : 
    AppLoader(std::move(file_)), 
    override_update(override_update_), 
    is_hbl(false) 
{
    const FileSys::VirtualDir file_dir = file->GetContainingDirectory();
    romfs_exefs_dir = file_dir;
    const std::vector<FileSys::VirtualDir> sidecar_dirs = FindSidecarDirectories(file_dir);

    // Title ID
    const FileSys::VirtualFile npdm = file_dir->GetFile("main.npdm");
    if (npdm != nullptr)
    {
        const LoaderResultStatus res = metadata.Load(npdm);
        if (res == LoaderResultStatus::Success)
        {
            title_id = metadata.GetTitleID();        
        }
    }

    // Icon
    FileSys::VirtualFile icon_file = nullptr;
    for (const FileSys::VirtualDir & sidecar_dir : sidecar_dirs)
    {
        for (const char * const & language : FileSys::LANGUAGE_NAMES)
        {
            icon_file = sidecar_dir->GetFile("icon_" + std::string(language) + ".dat");
            if (icon_file != nullptr)
            {
                icon_data = icon_file->ReadAllBytes();
                break;
            }
        }
        if (icon_file != nullptr)
        {
            break;
        }
    }

    if (icon_data.empty())
    {
        // Any png, jpeg, or bmp file
        for (const FileSys::VirtualDir & sidecar_dir : sidecar_dirs)
        {
            const std::vector<FileSys::VirtualFile> files = sidecar_dir->GetFiles();
            const std::vector<FileSys::VirtualFile>::const_iterator icon_iter = std::find_if(files.begin(), files.end(), [](const FileSys::VirtualFile& f)
            {
                return f->GetExtension() == "png" || f->GetExtension() == "jpg" || f->GetExtension() == "bmp" || f->GetExtension() == "jpeg";
            });
            if (icon_iter != files.end())
            {
                icon_data = (*icon_iter)->ReadAllBytes();
                break;
            }
        }
    }

    // Metadata
    FileSys::VirtualFile nacp_file;
    for (const FileSys::VirtualDir & sidecar_dir : sidecar_dirs)
    {
        nacp_file = sidecar_dir->GetFile("control.nacp");
        if (nacp_file == nullptr)
        {
            const std::vector<FileSys::VirtualFile> files = sidecar_dir->GetFiles();
            const std::vector<FileSys::VirtualFile>::const_iterator nacp_iter = std::find_if(files.begin(), files.end(), [](const FileSys::VirtualFile& f) { return f->GetExtension() == "nacp"; });
            if (nacp_iter != files.end())
            {
                nacp_file = *nacp_iter;
            }
        }
        if (nacp_file != nullptr)
        {
            break;
        }
    }

    if (nacp_file != nullptr)
    {
        control.emplace(nacp_file);
        if (control->IsValid())
        {
            name = control->GetApplicationName();
        }
        else
        {
            control.reset();
        }
    }
}

AppLoader_DeconstructedRomDirectory::AppLoader_DeconstructedRomDirectory(FileSys::VirtualDir directory, bool override_update_, bool is_hbl_) :
    AppLoader(directory->GetFile("main")),
    dir(std::move(directory)),
    override_update(override_update_), 
    is_hbl(is_hbl_)
{
    romfs_exefs_dir = dir;
}

const FileSys::VirtualFile& AppLoader_DeconstructedRomDirectory::LooseRomFS()
{
    std::call_once(romfs_once, [this] {
        romfs = FindLooseRomFS(romfs_exefs_dir);
    });
    return romfs;
}

LoaderFileType AppLoader_DeconstructedRomDirectory::IdentifyType(const FileSys::VirtualFile & dir_file)
{
    if (FileSys::IsDirectoryExeFS(dir_file->GetContainingDirectory()))
    {
        return LoaderFileType::DeconstructedRomDirectory;
    }
    return LoaderFileType::Error;
}

AppLoader_DeconstructedRomDirectory::LoadResult AppLoader_DeconstructedRomDirectory::Load(Systemloader & loader, ISystemModules & systemModules)
{
    if (is_loaded)
    {
        return { LoaderResultStatus::ErrorAlreadyLoaded, {}};
    }

    // NCA/NSP loaders register their own RomFS factory; direct ExeFS loads do not.
    const bool standalone = dir == nullptr;
    if (dir == nullptr)
    {
        if (file == nullptr)
        {
            return { LoaderResultStatus::ErrorNullFile, {}};
        }

        dir = file->GetContainingDirectory();
    }

    // Read meta to determine title ID
    FileSys::VirtualFile npdm = dir->GetFile("main.npdm");
    if (npdm == nullptr)
    {
        return { LoaderResultStatus::ErrorMissingNPDM, {}};
    }

    const LoaderResultStatus result = metadata.Load(npdm);
    if (result != LoaderResultStatus::Success)
    {
        return {result, {}};
    }

    if (override_update || apply_exefs_mods)
    {
        const FileSys::PatchManager patch_manager(metadata.GetTitleID(), loader.GetFileSystemController(), loader.GetContentProvider());
        dir = patch_manager.PatchExeFS(dir, override_update);
    }

    // Reread in case PatchExeFS affected the main.npdm
    npdm = dir->GetFile("main.npdm");
    if (npdm == nullptr)
    {
        return {LoaderResultStatus::ErrorMissingNPDM, {}};
    }

    const LoaderResultStatus result2 = metadata.Reload(npdm);
    if (result2 != LoaderResultStatus::Success)
    {
        return {result2, {}};
    }
    metadata.Print();

    const bool is_application = metadata.GetPoolPartition() == PoolPartition::Application;
    LOG_INFO(Loader, "Process CPU: AArch{}, address-space type {}",
             metadata.Is64BitProgram() ? 64 : 32, static_cast<unsigned>(metadata.GetAddressSpaceType()));
    // Disable eligibility while publishing the new process metadata.
    g_settings->SetBool(NXCoreSetting::Is64BitProgram, false);
    g_settings->SetBool(NXCoreSetting::Has36BitAddressSpace, metadata.GetAddressSpaceType() == ProgramAddressSpaceType::Is36Bit);
    g_settings->SetBool(NXCoreSetting::Has39BitAddressSpace, metadata.GetAddressSpaceType() == ProgramAddressSpaceType::Is39Bit);
    g_settings->SetBool(NXCoreSetting::Is64BitProgram, metadata.Is64BitProgram());
    g_settings->SetInt(NXCpuSetting::NceMaxSvcId, static_cast<int32_t>(metadata.GetMaxSvcId()));

    IOperatingSystem & operatingSystem = systemModules.OperatingSystem();

    // Enable direct memory mapping in case of NCE.
    uint64_t fastmem_base = 0;
    if (is_application && g_settings->GetBool(NXCpuSetting::NceEnabled))
    {
        IDeviceMemory & buffer = operatingSystem.DeviceMemory();
        buffer.EnableDirectMappedAddress();
        fastmem_base = reinterpret_cast<uint64_t>(buffer.VirtualBasePointer());
#if defined(__APPLE__)
        if (fastmem_base == 0)
        {
            LOG_WARNING(Loader, "NCE address windows unavailable, falling back to Dynarmic before patching");
            g_settings->SetBool(NXCpuSetting::NceEnabled, false);
        }
#endif
    }

    IPatchCollectionPtr patch_ctx(systemModules.Cpu().CreatePatchCollection(is_application));
    const std::array static_modules = {"rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk"};
    std::size_t code_size{};
    // Both passes take the patch manager: patch sets add pages after a module, which the layout must hold
    const FileSys::PatchManager pm{metadata.GetTitleID(), loader.GetFileSystemController(), loader.GetContentProvider()};
    const bool is_64bit_program = metadata.Is64BitProgram();
    const bool list_nvn_functions = g_settings->DebugSettingsEnabled() && loaderSettings.findNvnFunctions;
    std::array<ModuleHooks, std::size(static_modules)> module_hooks;
    module_hooks.fill({.wanted = &loader.GetFunctionHooks(), .list_nvn_functions = list_nvn_functions});

    // Use the NSO module loader to figure out the code layout
    for (size_t i = 0; i < static_modules.size(); i++)
    {
        if (loader.PrepareRomCancelled())
        {
            return {LoaderResultStatus::ErrorCancelled, {}};
        }
        const char* const& module = static_modules[i];
        const FileSys::VirtualFile module_file{dir->GetFile(module)};
        if (!module_file)
        {
            continue;
        }

        const bool should_pass_arguments = std::strcmp(module, "rtld") == 0;
        const int32_t patch_index = patch_ctx ? patch_ctx->GetLastIndex() : -1;
        const std::optional<uint64_t> tentative_next_load_addr = AppLoader_NSO::LoadModule(loader, systemModules, *module_file, code_size, should_pass_arguments, false, pm, patch_ctx.Get(), patch_index, is_application, is_64bit_program, &module_hooks[i]);
        if (!tentative_next_load_addr)
        {
            return {LoaderResultStatus::ErrorLoadingNSO, {}};
        }

        if (patch_ctx)
        {
            patch_ctx->SaveIndex((uint32_t)i);
        }
        code_size = *tentative_next_load_addr;
    }

    if (list_nvn_functions)
    {
        LogNvnFunctions(static_modules, module_hooks);
    }

    // Add patch size to the total module size
    code_size += patch_ctx ? patch_ctx->GetTotalPatchSize() : 0;

    // Setup the process code layout
    uint64_t base_address = 0;
    uint64_t processID = 0;
    if (!operatingSystem.SetupCurrentProcess(code_size, metadata, fastmem_base, base_address, processID, is_hbl))
    {
        return {LoaderResultStatus::ErrorUnableToParseKernelMetadata, {}};
    }
    loader.SetProcessID(processID);
    loader.SetTitleID(metadata.GetTitleID());

    // Load NSO modules
    modules.clear();
    uint64_t next_load_addr{base_address};
    for (size_t i = 0; i < static_modules.size(); i++)
    {
        if (loader.PrepareRomCancelled())
        {
            return {LoaderResultStatus::ErrorCancelled, {}};
        }
        const char* const& module = static_modules[i];
        const FileSys::VirtualFile module_file{dir->GetFile(module)};
        if (!module_file)
        {
            continue;
        }

        const uint64_t load_addr{next_load_addr};
        const bool should_pass_arguments = std::strcmp(module, "rtld") == 0;
        const int32_t patch_index = patch_ctx ? patch_ctx->GetIndex((uint32_t)i) : -1;
        const std::optional<uint64_t> tentative_next_load_addr = AppLoader_NSO::LoadModule(loader, systemModules, *module_file, load_addr, should_pass_arguments, true, pm, patch_ctx.Get(), patch_index, is_application, is_64bit_program, &module_hooks[i]);
        if (!tentative_next_load_addr)
        {
            return {LoaderResultStatus::ErrorLoadingNSO, {}};
        }

        next_load_addr = *tentative_next_load_addr;
        if (is_application && std::strcmp(module, "main") == 0)
        {
            NSOHeader main_header{};
            if (module_file->ReadObject(&main_header) == sizeof(main_header))
            {
                const uint64_t main_address = load_addr +
                    (patch_ctx && patch_index >= 0 ? patch_ctx->GetPreTextSize(patch_index) : 0);
                loader.SetCheatTarget(metadata.GetTitleID(), processID, main_header.build_id,
                                      main_address, next_load_addr - main_address);
            }
        }
        modules.insert_or_assign(load_addr, module);
        LOG_DEBUG(Loader, "loaded module {} @ {:#X}", module, load_addr);
    }
    if (is_application)
    {
        LogFunctionHooks(loader.GetFunctionHooks(), static_modules, module_hooks);
        std::array<uint64_t, std::size(static_modules)> added_code{};
        std::ranges::transform(module_hooks, added_code.begin(), &ModuleHooks::added_code_hash);
        loader.SetAddedCodeHash(Common::CityHash64(reinterpret_cast<const char *>(added_code.data()), sizeof(added_code)));
    }

    if (standalone)
    {
        if (loader.PrepareRomCancelled())
        {
            return {LoaderResultStatus::ErrorCancelled, {}};
        }

        // Register even without a base RomFS. This preserves the process's filesystem
        // registration and lets the factory apply a LayeredFS override when present.
        loader.GetFileSystemController().RegisterProcess(
            processID, metadata.GetTitleID(),
            std::make_shared<FileSys::RomFSFactory>(
                LooseRomFS(), true, loader.GetContentProvider(), loader.GetFileSystemController()));
    }

    is_loaded = true;
    return {LoaderResultStatus::Success, LoadParameters{metadata.GetMainThreadPriority(), metadata.GetMainThreadStackSize(), base_address, processID}};
}

LoaderResultStatus AppLoader_DeconstructedRomDirectory::ReadRomFS(FileSys::VirtualFile& out_dir)
{
    if (LooseRomFS() == nullptr)
    {
        return LoaderResultStatus::ErrorNoRomFS;
    }

    out_dir = romfs;
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_DeconstructedRomDirectory::ReadControlData(FileSys::NACP& out_control)
{
    if (!control)
    {
        return LoaderResultStatus::ErrorNoControl;
    }
    out_control = *control;
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_DeconstructedRomDirectory::ReadIcon(uint8_t * buffer, uint32_t * bufferSize)
{
    if (icon_data.empty()) 
    {
        return LoaderResultStatus::ErrorNoIcon;
    }

    if (bufferSize == nullptr)
    {
        return LoaderResultStatus::ErrorNotImplemented;
    }
    if (buffer != nullptr && * bufferSize < (uint32_t)icon_data.size())
    {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    *bufferSize = (uint32_t)icon_data.size();
    if (buffer == nullptr)
    {
        return LoaderResultStatus::Success;
    }
    std::memcpy(buffer, icon_data.data(), icon_data.size());
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_DeconstructedRomDirectory::ReadProgramId(uint64_t& out_program_id)
{
    out_program_id = title_id;
    return LoaderResultStatus::Success;
}

LoaderResultStatus AppLoader_DeconstructedRomDirectory::ReadTitle(char * buffer, uint32_t * bufferSize)
{
    if (name.empty()) 
    {
        return LoaderResultStatus::ErrorNoControl;
    }
    if (bufferSize == nullptr)
    {
        return LoaderResultStatus::ErrorNotImplemented;
    }
    if (buffer != nullptr && *bufferSize < (uint32_t)name.size())
    {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    *bufferSize = (uint32_t)name.size();
    if (buffer == nullptr)
    {
        return LoaderResultStatus::Success;
    }
    std::memcpy(buffer, name.data(), name.size());
    return LoaderResultStatus::Success;
}

bool AppLoader_DeconstructedRomDirectory::IsRomFSUpdatable() const
{
    return false;
}

LoaderResultStatus AppLoader_DeconstructedRomDirectory::ReadNSOModules(Modules& out_modules)
{
    if (!is_loaded)
    {
        return LoaderResultStatus::ErrorNotInitialized;
    }

    out_modules = this->modules;
    return LoaderResultStatus::Success;
}

} // namespace Loader
