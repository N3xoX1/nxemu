#include "system_loader.h"
#include "core/loader/nx.h"
#include "core/file_sys/vfs/backing_read_traffic.h"
#include <module_common/log.h>
#include <nxemu-module-spec/cpu.h>
#include <nxemu-module-spec/system_loader.h>
#include "core/core.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/filesystem.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/save_transaction.h"
#include "core/file_sys/submission_package.h"
#include "core/file_sys/system_archive/system_archive.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_ivirtualfile.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_types.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/set/settings_types.h"
#include "core/loader/function_hooks.h"
#include "core/loader/loader.h"
#include "firmware_install.h"
#include "game_list_cache.h"
#include "loader_settings.h"
#include "loader_settings_identifiers.h"
#include "rom_info.h"
#include "common/hex_util.h"
#include <array>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <common/path.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <nxemu-core/settings/identifiers.h>
#include <yuzu_common/fs/fs.h>
#include <yuzu_common/fs/filesystem_interfaces.h>
#include <yuzu_common/fs/fs_util.h>
#include <yuzu_common/fs/path_util.h>

extern IModuleSettings * g_settings;
extern IModuleNotification * g_notify;

namespace
{
StorageId GetStorageIdForFrontendSlot(std::optional<FileSys::ContentProviderUnionSlot> slot)
{
    if (!slot.has_value())
    {
        return StorageId::None;
    }

    switch (*slot)
    {
    case FileSys::ContentProviderUnionSlot::UserNAND: return StorageId::NandUser;
    case FileSys::ContentProviderUnionSlot::SysNAND: return StorageId::NandSystem;
    case FileSys::ContentProviderUnionSlot::SDMC: return StorageId::SdCard;
    case FileSys::ContentProviderUnionSlot::FrontendManual: return StorageId::Host;
    }
    return StorageId::None;
}

const char * const kSupportedGameExtensions[] = {
    "dxci",
    "dnsp",
    "nx",
    "nro",
};
constexpr uint32_t kSupportedGameExtensionCount = (uint32_t)(sizeof(kSupportedGameExtensions) / sizeof(kSupportedGameExtensions[0]));

bool HasSupportedFileExtension(const char * fileName)
{
    std::string ext = Path(fileName).GetExtension();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    for (uint32_t i = 0; i < kSupportedGameExtensionCount; ++i)
    {
        if (ext == kSupportedGameExtensions[i])
        {
            return true;
        }
    }
    return false;
}

} // Anonymous namespace

class HostFilesystemImpl final :
    public IFilesystem
{
public:
    explicit HostFilesystemImpl(FileSys::VirtualFilesystem & vfs) :
        m_vfs(vfs)
    {
    }

    IVirtualDirectory * CreateDirectory(const char * path, VirtualFileOpenMode perms) override
    {
        if (!m_vfs || path == nullptr)
        {
            return nullptr;
        }
        FileSys::VirtualDir dir = m_vfs->CreateDirectory(path, perms);
        if (!dir)
        {
            return nullptr;
        }
        return std::make_unique<VirtualDirectoryImpl>(dir).release();
    }

private:
    FileSys::VirtualFilesystem & m_vfs;
};

struct Systemloader::Impl
{
    struct CheatTarget
    {
        uint64_t title_id;
        uint64_t process_id;
        std::array<uint8_t, 32> build_id;
        uint64_t main_address;
        uint64_t main_size;
    };
    std::optional<CheatTarget> cheat_target;
    // Taken by the loading thread and by the UI thread (reload and switches)
    std::mutex cheat_mutex;

    struct PreparedRom
    {
        std::string fileName;
        std::string title;
        std::vector<uint8_t> nacpData;
        std::string displayVersion;
        uint32_t version = 0;
        int32_t mainThreadPriority = 0;
        uint64_t mainThreadStackSize = 0;
    };

    explicit Impl(Systemloader & loader, ISystemModules & modules) :
        m_loader(loader),
        m_modules(modules),
        m_fsController(loader),
        m_manualContentProvider(std::make_unique<ManualContentProviderImpl>()),
        m_hostFilesystem(m_virtualFilesystem),
        m_gameListCache(loader),
        m_processID(0),
        m_titleID(0)
    {
    }
    ~Impl()
    {
        m_appLoader.reset();
    }

    Loader::AppLoader_NX * NxLoader() const
    {
        return m_appLoader ? m_appLoader->AsNx() : nullptr;
    }

    FileSys::VirtualFile m_file;
    std::shared_ptr<Loader::AppLoader> m_appLoader;
    std::unique_ptr<PreparedRom> m_preparedRom;
    std::atomic<bool> m_prepareCancelled{false};
    Loader::FunctionHooks m_functionHooks;
    uint64_t m_addedCodeHash{};
    Systemloader & m_loader;
    ISystemModules & m_modules;
    /// RealVfsFilesystem instance
    FileSys::VirtualFilesystem m_virtualFilesystem;
    std::unique_ptr<FileSys::ContentProviderUnion> m_contentProvider;
    ::FileSystemController m_fsController;
    std::unique_ptr<ManualContentProviderImpl> m_manualContentProvider;
    HostFilesystemImpl m_hostFilesystem;
    GameListCache m_gameListCache;
    uint64_t m_processID;
    uint64_t m_titleID;
};

Systemloader::Systemloader(ISystemModules & modules) :
    impl(std::make_unique<Impl>(*this, modules))
{
}

Systemloader::~Systemloader()
{
    impl->m_appLoader.reset();
    impl->m_file.reset();
    impl.reset();
}

bool Systemloader::Initialize()
{
    SetupLoaderSetting();
    if (impl->m_virtualFilesystem == nullptr)
    {
        impl->m_virtualFilesystem = std::make_shared<FileSys::RealVfsFilesystem>();
    }
    if (impl->m_contentProvider == nullptr)
    {
        impl->m_contentProvider = std::make_unique<FileSys::ContentProviderUnion>();
    }
    impl->m_contentProvider->SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual, &impl->m_manualContentProvider->Provider());
    FirmwareInstall::RecoverInterrupted();
    impl->m_fsController.CreateFactories(*impl->m_virtualFilesystem, false);
    return true;
}

uint32_t Systemloader::GetSupportedGameExtensions(const char ** extensions, uint32_t maxCount) const
{
    if (extensions != nullptr && maxCount > 0)
    {
        const uint32_t copyCount = maxCount < kSupportedGameExtensionCount ? maxCount : kSupportedGameExtensionCount;
        for (uint32_t i = 0; i < copyCount; ++i)
        {
            extensions[i] = kSupportedGameExtensions[i];
        }
    }
    return kSupportedGameExtensionCount;
}

bool Systemloader::LoadRom(const char * fileName, uint64_t program_id, int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type)
{
    impl->m_prepareCancelled.store(false, std::memory_order_relaxed);
    return PrepareRom(fileName, program_id, program_index, previous_program_index, launch_type) && StartPreparedRom();
}

void Systemloader::SetCheatTarget(uint64_t title_id, uint64_t process_id,
                                  const std::array<uint8_t, 32> & build_id,
                                  uint64_t main_address, uint64_t main_size)
{
    {
        std::scoped_lock lock{impl->cheat_mutex};
        impl->cheat_target = Impl::CheatTarget{title_id, process_id, build_id, main_address, main_size};
    }
    LoadCheats(false);
}

void Systemloader::SetAddedCodeHash(uint64_t hash)
{
    impl->m_addedCodeHash = hash;
}

uint64_t Systemloader::AddedCodeHash() const
{
    return impl->m_addedCodeHash;
}

const Loader::FunctionHooks & Systemloader::GetFunctionHooks() const
{
    return impl->m_functionHooks;
}

void Systemloader::OnHookedCall(uint32_t index, uint64_t * arguments)
{
    impl->m_functionHooks.Call(index, arguments);
}

bool Systemloader::ReloadCheats()
{
    LOG_INFO(Loader, "Reloading the cheat files");
    return LoadCheats(true);
}

namespace
{
std::string CheatKeyPrefix(const std::array<uint8_t, 32> & build_id, std::string_view source)
{
    return Common::HexToString(std::span{build_id}.first<8>()) + "/" + std::string(source) + "/";
}

std::string CheatSourceName(const FileSys::VirtualFile & file)
{
    // <mod>/cheats/<build id>.txt: the mod folder names the file in the saved state
    const FileSys::VirtualDir cheats = file->GetContainingDirectory();
    const FileSys::VirtualDir mod = cheats != nullptr ? cheats->GetParentDirectory() : nullptr;
    return mod != nullptr ? mod->GetName() : file->GetName();
}
} // namespace

bool Systemloader::SetCheatEnabled(uint32_t id, bool enabled)
{
    std::scoped_lock lock{impl->cheat_mutex};
    if (!impl->cheat_target)
    {
        return false;
    }
    struct Found
    {
        uint32_t id;
        std::optional<std::pair<std::string, std::string>> cheat;
    } found{id, std::nullopt};
    impl->m_modules.OperatingSystem().VisitCheats(
        [](uint32_t cheat_id, const char * source, const char * name, bool, void * context) {
            Found & search = *static_cast<Found *>(context);
            if (cheat_id == search.id)
            {
                search.cheat.emplace(source, name);
            }
        }, &found);
    if (!found.cheat || !impl->m_modules.OperatingSystem().SetCheatEnabled(id, enabled))
    {
        return false;
    }
    LOG_INFO(Loader, "Cheat [{}] from {} switched {}", found.cheat->second, found.cheat->first, enabled ? "on" : "off");
    const Impl::CheatTarget & target = *impl->cheat_target;
    SetLoaderCheatDisabled(target.title_id, CheatKeyPrefix(target.build_id, found.cheat->first) + found.cheat->second, !enabled);
    return true;
}

bool Systemloader::LoadCheats(bool reload)
{
    std::scoped_lock lock{impl->cheat_mutex};
    if (!impl->cheat_target)
    {
        return false;
    }
    const Impl::CheatTarget & target = *impl->cheat_target;
    const FileSys::PatchManager manager{target.title_id, GetFileSystemController(), GetContentProvider()};
    const std::vector<FileSys::VirtualFile> files = manager.CollectCheatFiles(target.build_id);
    struct CheatSource
    {
        std::string name;
        std::string text;
        std::string source;
        std::string disabled;
    };
    const std::vector<std::string> * saved = nullptr;
    if (const TitleIdStringListMap::const_iterator itr = loaderSettings.disabled_cheats.find(target.title_id);
        itr != loaderSettings.disabled_cheats.end())
    {
        saved = &itr->second;
    }
    std::vector<CheatSource> sources;
    size_t remaining = CHEAT_FILE_TEXT_MAX_BATCH_BYTES;
    for (const FileSys::VirtualFile & file : files)
    {
        const size_t size = file->GetSize();
        if (size == 0)
        {
            continue;
        }
        if (size > remaining)
        {
            LOG_WARNING(Loader, "Oversized cheat file {}", file->GetFullPath());
            if (reload)
            {
                return false;
            }
            continue;
        }
        std::string text(size, '\0');
        if (file->Read(reinterpret_cast<uint8_t *>(text.data()), size) != size)
        {
            LOG_WARNING(Loader, "Could not read cheat file {}", file->GetFullPath());
            if (reload)
            {
                return false;
            }
            continue;
        }
        remaining -= size;
        std::string source = CheatSourceName(file);
        std::string disabled;
        if (saved != nullptr)
        {
            const std::string prefix = CheatKeyPrefix(target.build_id, source);
            for (const std::string & key : *saved)
            {
                if (key.size() > prefix.size() && key.starts_with(prefix))
                {
                    disabled.append(key, prefix.size()).push_back('\n');
                }
            }
        }
        sources.push_back({file->GetFullPath(), std::move(text), std::move(source), std::move(disabled)});
    }
    std::vector<CheatFileText> texts;
    texts.reserve(sources.size());
    for (const CheatSource & source : sources)
    {
        texts.push_back({source.name.c_str(), source.text.data(), static_cast<uint32_t>(source.text.size()),
                         source.source.c_str(), source.disabled.c_str()});
    }
    return impl->m_modules.OperatingSystem().LoadCheats(target.process_id, target.build_id.data(),
        target.main_address, target.main_size, texts.data(), static_cast<uint32_t>(texts.size()), reload);
}

bool Systemloader::PrepareRom(const char * fileName, uint64_t program_id, int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type)
{
    impl->m_preparedRom.reset();
    impl->m_addedCodeHash = 0;
    {
        std::scoped_lock lock{impl->cheat_mutex};
        impl->cheat_target.reset();
    }
    g_settings->SetInt(NXCoreSetting::GameLoadResult, (int32_t)LoaderResultStatus::ErrorNotInitialized);
    if (fileName == nullptr || fileName[0] == '\0')
    {
        return false;
    }
    
    g_settings->SetInt(NXCoreSetting::EmulationState, (int32_t)EmulationState::LoadingRom);
    impl->m_file = Core::GetGameFileFromPath(impl->m_virtualFilesystem, fileName);
    // A mod may have been added to a game directory since the scan, or the game started before one
    if (!impl->m_gameListCache.RefreshModFolders([this]() { return PrepareRomCancelled(); }))
    {
        g_settings->SetInt(NXCoreSetting::GameLoadResult, (int32_t)LoaderResultStatus::ErrorCancelled);
        g_settings->SetInt(NXCoreSetting::EmulationState, (int32_t)EmulationState::Stopped);
        return false;
    }
    impl->m_appLoader = Loader::GetLoader(*this, impl->m_file, program_id, program_index, fileName);
    if (!impl->m_appLoader)
    {
        g_notify->DisplayError("The file format is not supported.", "Error loading file!");
        g_settings->SetInt(NXCoreSetting::EmulationState, (int32_t)EmulationState::Stopped);
        return false;
    }

    g_settings->SetInt(NXCoreSetting::EmulationState, (int32_t)EmulationState::RomLoaded);
    Loader::AppLoader * app_loader = impl->m_appLoader.get();
    const LoaderFileType file_type = impl->m_appLoader->GetFileType();
    if (file_type == LoaderFileType::Unknown || file_type == LoaderFileType::Error)
    {
        g_notify->DisplayError("The file format is not supported.", "Error loading file!");
        g_settings->SetInt(NXCoreSetting::EmulationState, (int32_t)EmulationState::Stopped);
        return false;
    }
    uint64_t loaded_program_id = 0;
    const LoaderResultStatus res = app_loader->ReadProgramId(loaded_program_id);
    if (res == LoaderResultStatus::Success)
    {
        ManualContentProvider().ClearAllEntries();
        {
            ::RomInfo loadedRom(*this, impl->m_file, impl->m_appLoader);
            loadedRom.PrepareManualContent();
        }
    }
    else
    {
        LOG_ERROR(Core, "Failed to find title id for ROM!");
    }

    uint32_t title_size = 0;
    std::string title = "Unknown program";
    LoaderResultStatus result = app_loader->ReadTitle(nullptr, &title_size);
    if (result == LoaderResultStatus::Success)
    {
        title.resize(title_size);
        result = app_loader->ReadTitle(title.data(), &title_size);
    }
    if (result != LoaderResultStatus::Success)
    {
        LOG_ERROR(Core, "Failed to read title for ROM!");
    }
    if (PrepareRomCancelled())
    {
        g_settings->SetInt(NXCoreSetting::GameLoadResult, (int32_t)LoaderResultStatus::ErrorCancelled);
        g_settings->SetInt(NXCoreSetting::EmulationState, (int32_t)EmulationState::Stopped);
        return false;
    }

    IOperatingSystem & operatingSystem = impl->m_modules.OperatingSystem();
    operatingSystem.SetApplicationLaunchParameters(program_index, previous_program_index, launch_type);

    impl->m_functionHooks.Clear();
    impl->m_modules.SystemReady(impl->m_functionHooks);
    const auto [load_result, load_parameters] = app_loader->Load(*this, impl->m_modules);
    if (load_result != LoaderResultStatus::Success)
    {
        g_settings->SetInt(NXCoreSetting::GameLoadResult, (int32_t)load_result);
        if (load_result == LoaderResultStatus::ErrorCancelled)
        {
            LOG_INFO(Core, "ROM load cancelled");
        }
        else
        {
            LOG_CRITICAL(Core, "Failed to load ROM (Error {})!", load_result);
        }
        g_settings->SetInt(NXCoreSetting::EmulationState, (int32_t)EmulationState::Stopped);
        return false;
    }
    std::vector<uint8_t> nacp_data;
    std::string display_version;
    FileSys::NACP nacp;
    if (app_loader->ReadControlData(nacp) == LoaderResultStatus::Success)
    {
        nacp_data = nacp.GetRawBytes();
        display_version = nacp.GetVersionString();
    }
    else
    {
        nacp_data.resize(sizeof(FileSys::RawNACP));
    }

    FileSys::PatchManager pm(impl->m_titleID, impl->m_fsController, *impl->m_contentProvider);

    impl->m_preparedRom = std::make_unique<Impl::PreparedRom>();
    impl->m_preparedRom->fileName = fileName;
    impl->m_preparedRom->title = std::move(title);
    impl->m_preparedRom->nacpData = std::move(nacp_data);
    impl->m_preparedRom->displayVersion = std::move(display_version);
    impl->m_preparedRom->version = impl->NxLoader() != nullptr ? impl->NxLoader()->SelectedVersion() : pm.GetGameVersion().value_or(0);
    impl->m_preparedRom->mainThreadPriority = load_parameters->main_thread_priority;
    impl->m_preparedRom->mainThreadStackSize = load_parameters->main_thread_stack_size;
    return true;
}

void Systemloader::CancelPrepareRom()
{
    impl->m_prepareCancelled.store(true, std::memory_order_relaxed);
}

bool Systemloader::PrepareRomCancelled() const
{
    return impl->m_prepareCancelled.load(std::memory_order_relaxed);
}

bool Systemloader::StartPreparedRom()
{
    if (impl->m_preparedRom == nullptr)
    {
        return false;
    }
    std::unique_ptr<Impl::PreparedRom> prepared = std::move(impl->m_preparedRom);

    g_settings->SetString(NXCoreSetting::GameName, prepared->title.c_str());
    g_settings->SetString(NXCoreSetting::GameFile, prepared->fileName.c_str());
    g_settings->SetBool(NXCoreSetting::EmulationRunning, true);
    if (g_settings->GetInt(NXCoreSetting::GpuInitializationState) == (int32_t)GpuInitializationState::Failed)
    {
        LOG_ERROR(Core, "GPU initialization failed; not starting the application process");
        return false;
    }

    // TODO(DarkLordZach): When FSController/Game Card Support is added, if
    // current_process_game_card use correct StorageId
    StorageId baseGameStorageId = GetStorageIdForFrontendSlot(impl->m_contentProvider->GetSlotForEntry(impl->m_titleID, LoaderContentRecordType::Program));
    StorageId updateStorageId = GetStorageIdForFrontendSlot(impl->m_contentProvider->GetSlotForEntry(FileSys::GetUpdateTitleID(impl->m_titleID), LoaderContentRecordType::Program));
    if (const Loader::AppLoader_NX * nx_loader = impl->NxLoader()) {
        baseGameStorageId=StorageId::Host;
        updateStorageId=nx_loader->UpdateSelected() ? StorageId::Host : StorageId::None;
    }

    g_settings->SetInt(NXCoreSetting::GameLoadResult, (int32_t)LoaderResultStatus::Success);
    impl->m_modules.Cpu().SetApplication(impl->m_titleID, prepared->displayVersion.c_str());
    impl->m_modules.OperatingSystem().StartApplicationProcess(prepared->mainThreadPriority, prepared->mainThreadStackSize, prepared->version, baseGameStorageId, updateStorageId, prepared->nacpData.data(), (uint32_t)prepared->nacpData.size());
    return true;
}

IRomInfo * Systemloader::RomInfo(const char * fileName, uint64_t programId, uint64_t programIndex)
{
    if (fileName == nullptr || fileName[0] == '\0')
    {
        return nullptr;
    }
    // Loose titles can be opened as exefs/main, the ExeFS directory, or the title root.
    if (!HasSupportedFileExtension(fileName))
    {
        const std::filesystem::path path{Common::FS::ToU8String(fileName)};
        if (path.filename() != "main" && !Common::FS::IsDir(path))
        {
            return nullptr;
        }
    }
    const FileSys::VirtualFile file = Core::GetGameFileFromPath(impl->m_virtualFilesystem, fileName);
    if (!file)
    {
        return nullptr;
    }

    std::shared_ptr<Loader::AppLoader> app_loader = Loader::GetLoader(*this, file, programId, programIndex,fileName);
    if (!app_loader)
    {
        return nullptr;
    }
    return std::make_unique<::RomInfo>(*this, file, std::move(app_loader)).release();
}

IRomInfo * Systemloader::FileRomInfo(IVirtualFile * file, uint64_t programId, uint64_t programIndex)
{
    if (file == nullptr)
    {
        return nullptr;
    }

    IVirtualFile * const owned_file = file->Duplicate();
    if (owned_file == nullptr)
    {
        return nullptr;
    }

    const FileSys::VirtualFile vfile = std::make_shared<VfsVirtualFile>(owned_file);
    std::shared_ptr<Loader::AppLoader> app_loader = Loader::GetLoader(*this, vfile, programId, programIndex);
    if (!app_loader)
    {
        return nullptr;
    }

    return std::make_unique<::RomInfo>(*this, vfile, std::move(app_loader)).release();
}

IRomInfo * Systemloader::LoadedRomInfo()
{
    std::unique_ptr<::RomInfo> info = std::make_unique<::RomInfo>(*this, impl->m_file, impl->m_appLoader);
    return info.release();
}

IRomInfo * Systemloader::CachedGameInfo(const char * path)
{
    return path != nullptr && *path != '\0' ? impl->m_gameListCache.Lookup(path) : nullptr;
}

bool Systemloader::ScanGameList(const char * const * gameDirs, const bool * scanSubfolders, uint32_t gameDirCount, IGameListScanCallback & callback)
{
    std::vector<GameDirectory> dirs;
    for (uint32_t i = 0; i < gameDirCount; i++)
    {
        if (gameDirs[i] != nullptr && gameDirs[i][0] != '\0')
        {
            dirs.push_back({gameDirs[i], scanSubfolders != nullptr && scanSubfolders[i]});
        }
    }
    return impl->m_gameListCache.Scan(dirs, callback);
}

bool Systemloader::ScanGameFiles(const GameFileEntry * files, uint32_t fileCount, IGameListScanCallback & callback)
{
    std::vector<GameListCache::ScanFile> list;
    list.reserve(fileCount);
    for (uint32_t i = 0; i < fileCount; i++)
    {
        if (files[i].path != nullptr && files[i].path[0] != '\0')
        {
            list.push_back({files[i].path, files[i].size, files[i].modifiedTime});
        }
    }
    return impl->m_gameListCache.ScanFiles(list, callback);
}

std::vector<std::string> Systemloader::ModFolders(uint64_t titleId)
{
    return impl->m_gameListCache.ModFolders(titleId);
}

std::vector<std::string> Systemloader::GameDirectoryAddOnFiles(uint64_t baseProgramId)
{
    return impl->m_gameListCache.GameDirectoryAddOnFiles(baseProgramId);
}

FileSys::VirtualFilesystem Systemloader::GetFilesystem()
{
    return impl->m_virtualFilesystem;
}

FileSystemController & Systemloader::GetFileSystemController()
{
    return impl->m_fsController;
}

FileSys::ContentProvider & Systemloader::GetContentProvider()
{
    if (Loader::AppLoader_NX * nx_loader = impl->NxLoader()) {
        if (nx_loader->GetStatus()==LoaderResultStatus::Success) return nx_loader->ContentProvider(*impl->m_contentProvider);
    }
    return *impl->m_contentProvider;
}

void Systemloader::RegisterContentProvider(FileSys::ContentProviderUnionSlot slot, FileSys::ContentProvider * provider)
{
    impl->m_contentProvider->SetSlot(slot, provider);
}

void Systemloader::SetProcessID(uint64_t processID)
{
    impl->m_processID = processID;
}

void Systemloader::SetTitleID(uint64_t titleID)
{
    impl->m_titleID = titleID;
}

IFileSystemController & Systemloader::FileSystemController()
{
    return impl->m_fsController;
}

IContentProvider & Systemloader::ContentProvider()
{
    return *impl->m_contentProvider;
}

IFilesystem & Systemloader::Filesystem()
{
    return impl->m_hostFilesystem;
}

IVirtualFile * Systemloader::SynthesizeSystemArchive(const uint64_t title_id)
{
    FileSys::VirtualFile file = FileSys::SystemArchive::SynthesizeSystemArchive(title_id);
    if (file)
    {
        return std::make_unique<VirtualFileImpl>(file).release();
    }
    return nullptr;
}

IVirtualFile * Systemloader::CreateMemoryFile(const uint8_t * data, uint64_t size, const char * name)
{
    if (name == nullptr)
    {
        return nullptr;
    }
    if (size > 0 && data == nullptr)
    {
        return nullptr;
    }

    std::vector<uint8_t> copy;
    if (size > 0)
    {
        copy.assign(data, data + size);
    }

    FileSys::VirtualFile file = std::make_shared<FileSys::VectorVfsFile>(std::move(copy), name);
    return std::make_unique<VirtualFileImpl>(file).release();
}

uint32_t Systemloader::GetContentProviderEntriesCount(bool useTitleType, LoaderTitleType titleType, bool useContentRecordType, LoaderContentRecordType contentRecordType, bool useTitleId, unsigned long long titleId)
{
    const FileSys::ContentProviderUnion & rcu = *impl->m_contentProvider;
    std::optional<LoaderTitleType> title = useTitleType ? std::optional<LoaderTitleType>((LoaderTitleType)titleType) : std::nullopt;
    std::optional<LoaderContentRecordType> record = useContentRecordType ? std::optional<LoaderContentRecordType>((LoaderContentRecordType)contentRecordType) : std::nullopt;
    std::optional<uint64_t> id = useTitleId ? std::optional<uint64_t>(titleId) : std::nullopt;
    const std::vector<ContentProviderEntry> list = rcu.ListEntriesFilter(title, record, id);
    return (uint32_t)list.size();
}

uint32_t Systemloader::GetContentProviderEntries(bool useTitleType, LoaderTitleType titleType, bool useContentRecordType, LoaderContentRecordType contentRecordType, bool useTitleId, unsigned long long titleId, ContentProviderEntry * entries, uint32_t entryCount)
{
    if (entries == nullptr || entryCount == 0)
    {
        return 0;
    }
    const FileSys::ContentProviderUnion & rcu = *impl->m_contentProvider;
    std::optional<LoaderTitleType> title = useTitleType ? std::optional<LoaderTitleType>((LoaderTitleType)titleType) : std::nullopt;
    std::optional<LoaderContentRecordType> record = useContentRecordType ? std::optional<LoaderContentRecordType>((LoaderContentRecordType)contentRecordType) : std::nullopt;
    std::optional<uint64_t> id = useTitleId ? std::optional<uint64_t>(titleId) : std::nullopt;
    const std::vector<ContentProviderEntry> list = rcu.ListEntriesFilter(title, record, id);
    entryCount = std::min((uint32_t)list.size(), entryCount);
    memcpy(entries, list.data(), entryCount * sizeof(ContentProviderEntry));
    return entryCount;
}

IFileSysNCA * Systemloader::GetContentProviderEntry(uint64_t title_id, LoaderContentRecordType type)
{
    return GetContentProvider().GetEntryNCA(title_id, type).release();
}

bool Systemloader::GetActiveProgramContent(uint64_t program_id, ActiveProgramContent & out)
{
    out = {};
    if (!impl->m_appLoader) return false;
    uint64_t loaded_id{};
    if (impl->m_appLoader->ReadProgramId(loaded_id) != LoaderResultStatus::Success || loaded_id != program_id) return false;
    if (Loader::AppLoader_NX * nx_loader = impl->NxLoader())
        return nx_loader->ActiveContent(out);
    FileSys::ContentProvider & provider = GetContentProvider();
    const FileSys::PatchManager pm(program_id, GetFileSystemController(), provider);
    const std::vector<FileSys::Patch> patches = pm.GetPatches();
    const FileSys::Patch * active_update = nullptr;
    for (const FileSys::Patch & patch : patches)
    {
        // A mod layering files over the RomFS leaves the content unidentified. ExeFS patches and cheats
        // (60 FPS and the like) keep it identified, and are reported in code_mods.
        if (patch.type == FileSys::PatchType::Mod && patch.enabled && patch.replaces_romfs) return false;
        if (patch.type != FileSys::PatchType::Update) continue;
        out.update_available = true;
        if (!patch.enabled) continue;
        if (active_update) return false;
        active_update = &patch;
    }
    std::unique_ptr<FileSys::NCA> base = provider.GetEntryNCA(program_id, LoaderContentRecordType::Program);
    if (!base || base->GetStatus() != LoaderResultStatus::Success) return false;
    if (std::unique_ptr<FileSys::NCA> control = provider.GetEntryNCA(program_id, LoaderContentRecordType::Control))
    {
        const FileSys::PatchManager::Metadata metadata = FileSys::ParseControlRomFS(control->RomFS());
        if (metadata.first) std::snprintf(out.base_version, sizeof(out.base_version), "%s", metadata.first->GetVersionString());
    }
    std::unique_ptr<FileSys::NCA> update;
    if (active_update)
    {
        const uint64_t update_id = program_id | 0x800;
        const FileSys::ManualContentProvider * manual = provider.GetManualContentProvider();
        FileSys::VirtualFile file;
        if (manual && !manual->ListUpdateVersions(update_id).empty())
        {
            // GetEntryNCA(update_id) alone can return the newest installed
            // update, even when the player selected an older one.
            file = manual->GetEntryForVersion(update_id, LoaderContentRecordType::Program, active_update->numeric_version);
        }
        else file = provider.GetEntryRaw(update_id, LoaderContentRecordType::Program);
        if (!file) return false;
        update = std::make_unique<FileSys::NCA>(file, base.get());
        if (update->GetStatus() != LoaderResultStatus::Success || (!update->GetExeFS() && !update->RomFS())) return false;
        out.update_enabled = true;
        std::snprintf(out.update_version, sizeof(out.update_version), "%s", active_update->version.c_str());
    }
    std::snprintf(out.code_mods, sizeof(out.code_mods), "%s", pm.HashEnabledCodeMods().c_str());
    out.base_program = base.release();
    out.update_program = update.release();
    return true;
}

IFileSysNACP * Systemloader::ReadControlData()
{
    if (impl->m_appLoader == nullptr)
    {
        return nullptr;
    }

    FileSys::NACP nacp;
    if (impl->m_appLoader->ReadControlData(nacp) != LoaderResultStatus::Success)
    {
        return nullptr;
    }

    return new FileSys::NACP(nacp);
}

IFileSysNACP * Systemloader::GetPMControlMetadata(uint64_t programID)
{
    if (impl->NxLoader() != nullptr) {
        uint64_t active=0;
        if (impl->m_appLoader->ReadProgramId(active)!=LoaderResultStatus::Success || active!=programID) return nullptr;
        return ReadControlData();
    }
    const FileSys::PatchManager pm(programID, GetFileSystemController(), GetContentProvider());
    FileSys::PatchManager::Metadata metadata = pm.GetControlMetadata();
    if (metadata.first == nullptr)
    {
        return nullptr;
    }
    return metadata.first.release();
}

namespace {

// A null, zero-sized buffer queries the size. Other calls copy the complete payload.
// The reader must report the number of bytes actually read, never its requested size.
template <typename IconReader>
LoaderResultStatus ReadApplicationControlData(std::span<const uint8_t> nacp, uint64_t icon_size,
                                              IconReader&& read_icon, uint8_t* buffer, uint32_t buffer_size,
                                              uint32_t& actual_size) {
    actual_size = 0;
    if (nacp.size() != APPLICATION_CONTROL_DATA_NACP_SIZE) {
        return LoaderResultStatus::ErrorNoControl;
    }
    if (icon_size > APPLICATION_CONTROL_DATA_MAX_ICON_SIZE) {
        return LoaderResultStatus::ErrorNoIcon;
    }
    const uint32_t size = APPLICATION_CONTROL_DATA_NACP_SIZE + static_cast<uint32_t>(icon_size);
    if (buffer == nullptr && buffer_size == 0) {
        actual_size = size;
        return LoaderResultStatus::Success;
    }
    if (buffer == nullptr || buffer_size < size) {
        return LoaderResultStatus::ErrorBufferTooSmall;
    }
    if (icon_size != 0 && read_icon(buffer + APPLICATION_CONTROL_DATA_NACP_SIZE, icon_size) != icon_size) {
        return LoaderResultStatus::ErrorNoIcon;
    }
    std::memcpy(buffer, nacp.data(), APPLICATION_CONTROL_DATA_NACP_SIZE);
    actual_size = size;
    return LoaderResultStatus::Success;
}

} // namespace

LoaderResultStatus Systemloader::GetPMControlData(uint64_t program_id, uint8_t * buffer,
                                                 uint32_t buffer_size, uint32_t & actual_size)
{
    actual_size = 0;
    if (impl->NxLoader() != nullptr) {
        uint64_t active=0; FileSys::NACP nacp;
        if (impl->m_appLoader->ReadProgramId(active)!=LoaderResultStatus::Success || active!=program_id ||
            impl->m_appLoader->ReadControlData(nacp)!=LoaderResultStatus::Success) return LoaderResultStatus::ErrorNoControl;
        uint32_t icon_size=0;
        impl->m_appLoader->ReadIcon(nullptr,&icon_size);
        return ReadApplicationControlData(nacp.GetRawBytes(),icon_size,
            [&](uint8_t* output,uint64_t size) { uint32_t capacity=static_cast<uint32_t>(size); return impl->m_appLoader->ReadIcon(output,&capacity)==LoaderResultStatus::Success ? uint64_t(capacity) : uint64_t(0); },
            buffer,buffer_size,actual_size);
    }
    const FileSys::PatchManager pm(program_id, GetFileSystemController(), GetContentProvider());
    const FileSys::PatchManager::Metadata metadata = pm.GetControlMetadata();
    if (metadata.first == nullptr || !metadata.first->IsValid())
    {
        return LoaderResultStatus::ErrorNoControl;
    }
    static_assert(sizeof(FileSys::RawNACP) == APPLICATION_CONTROL_DATA_NACP_SIZE);
    const std::vector<uint8_t> nacp = metadata.first->GetRawBytes();
    const FileSys::VirtualFile & icon = metadata.second;
    return ReadApplicationControlData(nacp, icon != nullptr ? icon->GetSize() : 0,
        [&icon](uint8_t * destination, uint64_t size) {
            return icon->Read(destination, static_cast<size_t>(size), 0);
        }, buffer, buffer_size, actual_size);
}

IManualContentProvider & Systemloader::ManualContentProvider()
{
    return *(impl->m_manualContentProvider.get());
}

void Systemloader::SetDisabledAddons(uint64_t program_id, const char * const * names, uint32_t count)
{
    std::vector<std::string> disabled;
    if (names != nullptr)
    {
        disabled.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            if (names[i] != nullptr && names[i][0] != '\0')
            {
                disabled.emplace_back(names[i]);
            }
        }
    }
    FileSys::SetDisabledAddOns(program_id, impl->m_fsController, std::move(disabled));
}

bool Systemloader::IsAddonDisabled(uint64_t program_id, const char * name) const
{
    if (name == nullptr || name[0] == '\0')
    {
        return false;
    }

    return FileSys::IsAddOnDisabled(program_id, impl->m_fsController, name);
}

uint32_t Systemloader::GetInstalledFirmwareDisplayVersion(char * buffer, uint32_t buffer_size) const
{
    if (buffer == nullptr || buffer_size == 0)
    {
        return 0;
    }
    buffer[0] = '\0';
    FirmwareInstall::Version firmware{};
    if (!FirmwareInstall::ReadInstalledVersion(impl->m_fsController, firmware))
    {
        return 0;
    }
    const std::string version = FirmwareInstall::DisplayVersion(firmware);
    const uint32_t length = static_cast<uint32_t>(std::min(version.size(), static_cast<size_t>(buffer_size - 1)));
    std::memcpy(buffer, version.data(), length);
    buffer[length] = '\0';
    return length;
}

uint32_t Systemloader::GetGameCardFirmwareUpdate(const char * utf8_path, char * versionBuffer, uint32_t versionBufferSize) const
{
    if (utf8_path == nullptr || utf8_path[0] == '\0' || versionBuffer == nullptr || versionBufferSize == 0)
    {
        return 0;
    }
    versionBuffer[0] = '\0';
    FirmwareInstall::Version package{};
    if (!FirmwareInstall::ReadGameCardVersion(impl->m_virtualFilesystem, std::filesystem::path{Common::FS::ToU8String(utf8_path)}, package))
    {
        return 0;
    }
    FirmwareInstall::Version installed{};
    if (FirmwareInstall::ReadInstalledVersion(impl->m_fsController, installed) && !FirmwareInstall::IsNewer(package, installed))
    {
        return 0;
    }
    const std::string version = FirmwareInstall::DisplayVersion(package);
    const uint32_t length = static_cast<uint32_t>(std::min(version.size(), static_cast<size_t>(versionBufferSize - 1)));
    std::memcpy(versionBuffer, version.data(), length);
    versionBuffer[length] = '\0';
    return length;
}

namespace
{

std::shared_ptr<FileSys::SaveStore> OpenSaveStore()
{
    return FileSys::SaveStore::Get(Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir));
}

// Relative to the NAND. SaveStore refuses what is not a save.
std::string SavePath(const char * saveDirectory)
{
    const std::filesystem::path directory = std::filesystem::path{Common::FS::ToU8String(saveDirectory)}.lexically_normal();
    const std::u8string path = directory.lexically_relative(Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir).lexically_normal()).generic_u8string();
    return {path.begin(), path.end()};
}

} // namespace

uint32_t Systemloader::GetSaveBackups(uint64_t programId, const uint8_t * userId, SaveBackupInfo * backups, uint32_t maxCount)
{
    uint32_t count = 0;
    for (const FileSys::SaveBackup & backup : OpenSaveStore()->GameBackups(programId, userId))
    {
        if (count == maxCount)
        {
            break;
        }
        SaveBackupInfo & info = backups[count];
        if (backup.name.size() >= sizeof(info.name) || backup.save.size() >= sizeof(info.save))
        {
            continue;
        }
        info = {};
        backup.save.copy(info.save, sizeof(info.save) - 1);
        backup.name.copy(info.name, sizeof(info.name) - 1);
        std::string time = backup.name.substr(0, backup.name.rfind('.'));
        // "2026-12-27 21-34-05": a file name cannot have colons.
        if (time.size() >= 19 && time[10] == ' ' && time[13] == '-' && time[16] == '-')
        {
            time[13] = time[16] = ':';
        }
        time.copy(info.time, sizeof(info.time) - 1);
        info.size = backup.size;
        info.shared = backup.save.starts_with("user/save/device/") || backup.save.find("/00000000000000000000000000000000/") != std::string::npos;
        ++count;
    }
    return count;
}

bool Systemloader::RestoreSaveBackup(const SaveBackupInfo & backup)
{
    return OpenSaveStore()->Restore(backup.save, backup.name);
}

bool Systemloader::ExportSaveData(const char * saveDirectory, const char * zipPath)
{
    return OpenSaveStore()->Export(SavePath(saveDirectory), std::filesystem::path{Common::FS::ToU8String(zipPath)});
}

FirmwareInstallStatus Systemloader::InstallFirmwarePackage(const char * utf8_path, IFirmwareInstallObserver * observer, char * versionBuffer,
                                                           uint32_t versionBufferSize)
{
    if (versionBuffer != nullptr && versionBufferSize != 0)
    {
        versionBuffer[0] = '\0';
    }
    if (utf8_path == nullptr || utf8_path[0] == '\0')
    {
        return FirmwareInstallStatus::SourceUnreadable;
    }
    const FirmwareInstall::Result result =
        FirmwareInstall::Install(std::filesystem::path{Common::FS::ToU8String(utf8_path)}, impl->m_virtualFilesystem, impl->m_fsController, observer);
    if (versionBuffer != nullptr && versionBufferSize != 0)
    {
        const size_t length = std::min(result.version.size(), static_cast<size_t>(versionBufferSize - 1));
        std::memcpy(versionBuffer, result.version.data(), length);
        versionBuffer[length] = '\0';
    }
    return result.status;
}

void Systemloader::GetBackingReadTraffic(StorageReadTraffic* out) const {
    *out = FileSys::backing_read_traffic;
}
