#include "cpu_manager.h"
#include "arm_dynarmic_64.h"
#include "arm_dynarmic_32.h"
#include "cpu_model.h"
#include "cpu_settings.h"
#if defined(_M_X64) || defined(__x86_64__)
#include "aot/aot_compiler.h"
#include "aot/aot_recipe.h"
#include "aot/aot_runtime.h"
#endif
#include "patch/patch_collection.h"
#include <cstdlib>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>
#include <yuzu_common/fs/path_util.h>
#include <yuzu_common/guest_write_journal.h>
#include <yuzu_common/logging/log.h>
#if defined(_M_X64) || defined(__x86_64__)
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#endif
#if defined(_M_X64) || defined(ARCHITECTURE_x86_64) || defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
#include "exclusive_monitor_interface.h"
#endif
#if defined(NXEMU_HAS_NCE)
#include "cpu_settings_identifiers.h"
#include "nce/arm_nce.h"
#include "patch/runtime_code_patch.h"
#include <nxemu-module-spec/base.h>

extern IModuleSettings * g_settings;
#endif

#if defined(_M_X64) || defined(__x86_64__)
namespace
{
bool HasAotDisablingDiagFlag()
{
    namespace J = Common::GuestWriteJournal;
    return J::EnvFlag("NXEMU_DIAG_JIT_FASTMEM_CHECK", false) ||
           J::EnvFlag("NXEMU_DIAG_JIT_GLOBAL_MONITOR", false) ||
           J::EnvFlag("NXEMU_DIAG_JIT_NO_FOLD", false) ||
           J::EnvFlag("NXEMU_DIAG_JIT_BASELINE", false);
}

bool CanUseAot()
{
    using namespace NxCpu::Aot;
    constexpr uint32_t required = IsaSse42 | IsaAvx2 | IsaFma | IsaBmi1 | IsaBmi2 | IsaLzcnt;
    static const bool supported = (DetectHostIsaFlags() & required) == required;
    const bool config_compatible =
        !cpuSettings.cpu_debug_mode &&
        cpuSettings.cpuopt_ignore_memory_aborts &&
        !HasAotDisablingDiagFlag() &&
        (cpuSettings.cpu_accuracy == CpuAccuracy::Auto ||
         (cpuSettings.cpu_accuracy == CpuAccuracy::Unsafe &&
          cpuSettings.cpuopt_unsafe_fastmem_check &&
          cpuSettings.cpuopt_unsafe_ignore_global_monitor));
    return supported && config_compatible && IsFastmemEnabled() && IsAotTierEnabled();
}

// Hash of this module's file. Native code in the AOT cache only runs with the build that made it.
uint64_t AotBuildHash()
{
    static const uint64_t hash = [] {
        std::filesystem::path path;
#ifdef _WIN32
        HMODULE module = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&AotBuildHash), &module))
        {
            std::vector<wchar_t> name(32768);
            const DWORD length = GetModuleFileNameW(module, name.data(), static_cast<DWORD>(name.size()));
            if (length != 0 && length < name.size())
            {
                path = std::wstring(name.data(), length);
            }
        }
#else
        Dl_info info{};
        if (dladdr(reinterpret_cast<void *>(&AotBuildHash), &info) != 0 && info.dli_fname != nullptr)
        {
            path = info.dli_fname;
        }
#endif
        std::vector<uint8_t> bytes;
        if (!path.empty())
        {
            std::ifstream in(path, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        if (bytes.empty())
        {
            // No file to read: the compile time still tells builds apart
            static constexpr char stamp[] = __DATE__ " " __TIME__;
            return NxCpu::Aot::HashBytes64(stamp, sizeof(stamp)) | 1;
        }
        return NxCpu::Aot::HashBytes64(bytes.data(), bytes.size()) | 1;
    }();
    return hash;
}

std::filesystem::path AotCacheDir()
{
    if (const char * dir = std::getenv("NXEMU_AOT_CACHE_DIR"); dir && dir[0] != '\0')
    {
        return dir;
    }
    std::filesystem::path cache_root = Common::FS::GetYuzuPath(Common::FS::YuzuPath::CacheDir);
    if (!cache_root.empty())
    {
        return cache_root / "aot";
    }
    return std::filesystem::temp_directory_path() / "nxemu-aot-cache";
}
}
#endif

CpuInterface::CpuInterface(ISystemModules & modules, uint32_t processorCount) :
    m_modules(modules),
    m_monitor(processorCount)
{
}

CpuInterface::~CpuInterface()
{
#if defined(_M_X64) || defined(__x86_64__)
    if (m_aot_tier)
    {
        m_aot_tier->Shutdown();
    }
#endif
}

bool CpuInterface::Initialize(void)
{
    return true;
}

IExclusiveMonitor * CpuInterface::CreateExclusiveMonitor(IMemory & memory)
{
#if defined(_M_X64) || defined(ARCHITECTURE_x86_64) || defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    return new ExclusiveMonitor(memory, m_monitor);
#else
    // TODO(merry): Passthrough exclusive monitor
    return nullptr;
#endif
}

IPatchCollection * CpuInterface::CreatePatchCollection(bool is_application)
{
    return new PatchCollection(m_modules, is_application);
}

ICpuCore * CpuInterface::CreateCpuCore(ICoreSystem & system, bool is64Bit, bool usesWallClock, IKernelProcess & process, uint32_t coreIndex)
{
#if defined(NXEMU_HAS_NCE)
    // Only the application is patched and mapped for native execution, applets are emulated.
    if (is64Bit && process.IsApplication() && g_settings && g_settings->GetBool(NXCpuSetting::NceEnabled))
    {
        return new Core::ArmNce(system, usesWallClock, process, coreIndex);
    }
#endif
    if (is64Bit)
    {
        ArmDynarmic64 * core = new ArmDynarmic64(system, usesWallClock, process, m_monitor, coreIndex);
#if defined(_M_X64) || defined(__x86_64__)
        if (process.IsApplication() && coreIndex == 0)
        {
            const bool aot_can_use = CanUseAot();
            if (!aot_can_use)
            {
                LOG_WARNING(Core_ARM,
                            "[diag] AOT tier: off (accuracy={} debug={} ignore_aborts={} fastmem={} aot_tier={} "
                            "aot_recomp={} diag_disabled={})",
                            static_cast<int>(cpuSettings.cpu_accuracy), cpuSettings.cpu_debug_mode,
                            cpuSettings.cpuopt_ignore_memory_aborts, IsFastmemEnabled(), IsAotTierEnabled(),
                            IsAotRecompEnabled(), HasAotDisablingDiagFlag());
            }
        }
        if (process.IsApplication() && CanUseAot())
        {
            std::lock_guard lock(m_aot_mutex);
            if (!m_aot_tier || m_aot_tier->IsShutdown())
            {
                NxCpu::Aot::AotCompilerOptions comp_opts = IsAotRecompEnabled()
                                                               ? NxCpu::Aot::AotCompilerOptions::Recomp()
                                                               : NxCpu::Aot::AotCompilerOptions::Strict();
                comp_opts.inline_leaves = true;
                comp_opts.group_leaves = true;
                comp_opts.call_liveness = true;
                comp_opts.preempt_check = true;
                comp_opts.local_branch = true;
                comp_opts.join_suffixes = true;
                comp_opts.resume_entries = true;
                comp_opts.run_until_exit = true;
                comp_opts.fastmem_traps = true;
                comp_opts.fast_nan = !cpuSettings.cpu_debug_mode &&
                                     cpuSettings.cpu_accuracy == CpuAccuracy::Unsafe &&
                                     cpuSettings.cpuopt_unsafe_inaccurate_nan;
                uint32_t wt_l2 = 0, wt_l1 = 0;
                comp_opts.hw_write_track = process.GetPageTable().WriteTrackMap(wt_l2, wt_l1) == nullptr;
                comp_opts.guest.arch_features = ArchFeaturesOf(cpuSettings.cpu_model);
                comp_opts.guest.virtual_address_bits =
                    static_cast<uint8_t>(process.GetPageTable().GetAddressSpaceWidth());
                NxCpu::Aot::BackgroundTierOptions tier_opts;
                // RunThread samples scheduler entries, not every guest call.
                const auto threshold = [](const char* name, uint32_t fallback, bool allow_zero = false) {
                    if (const char* value = std::getenv(name)) {
                        const char* end = value + std::strlen(value);
                        uint32_t n{};
                        std::from_chars_result result = std::from_chars(value, end, n);
                        if (result.ec == std::errc{} && result.ptr == end && (allow_zero || n)) return n;
                    }
                    return fallback;
                };
                tier_opts.hot_threshold = threshold("NXEMU_AOT_HOT_THRESHOLD", 16);
                tier_opts.late_threshold = threshold("NXEMU_AOT_LATE_THRESHOLD", 128, true);
                tier_opts.max_tracked = threshold("NXEMU_AOT_MAX_TRACKED", 262144);
                tier_opts.chain_threshold = threshold("NXEMU_AOT_CHAIN_THRESHOLD", 2);
                tier_opts.cache_dir = AotCacheDir();
                tier_opts.cache_config = NxCpu::Aot::MakeDefaultHostConfig(
                    NxCpu::Aot::CodegenId::OwnSsaV1, 50, comp_opts.ToAbiId(), comp_opts.ToIrOptionFlags());
                tier_opts.cache_config.ir_options |= NxCpu::Aot::IrOptShareRegions;
                tier_opts.cache_config.build_hash = AotBuildHash();
                IMemory & mem = process.GetMemory();
                NxCpu::Aot::AotCompiler compiler(comp_opts);
                auto read_code = [&mem](uint64_t pc) -> std::optional<uint32_t> {
                    if (!mem.IsValidVirtualAddressRange(pc, sizeof(uint32_t)))
                    {
                        return std::nullopt;
                    }
                    return mem.Read32(pc);
                };
                tier_opts.read_code_block = [&mem](uint64_t pc, void * dst, size_t size) {
                    return mem.ReadBlock(pc, dst, size);
                };
                NxCpu::Aot::CompileCallback compile = compiler.MakeCompileCallback(std::move(read_code), {}, 0, tier_opts.read_code_block);
                m_aot_tier = std::make_shared<NxCpu::Aot::AotBackgroundTier>(std::move(tier_opts), std::move(compile));
                if (!NxCpu::Aot::AotCompiler::InstallTrampoline(*m_aot_tier))
                {
                    LOG_WARNING(Core_ARM, "[diag] AOT tier: off (trampoline install failed)");
                    m_aot_tier.reset();
                    return core;
                }
                const uint64_t arena_base = reinterpret_cast<uint64_t>(m_aot_tier->ArenaBase());
                LOG_WARNING(Core_ARM, "[diag] AOT tier: ON (recomp={} arena={:#x}..{:#x})",
                            IsAotRecompEnabled(), arena_base, arena_base + m_aot_tier->ArenaCapacity());
                for (const PendingAotModule & mod : m_pending_aot_modules)
                {
                    NxCpu::Aot::AotModuleKey key;
                    key.build_id = mod.build_id;
                    key.nso_hash = mod.nso_hash;
                    (void)m_aot_tier->RegisterModule(mod.code_base, mod.code_size, key, mod.targets);
                }
                m_pending_aot_modules.clear();
                if (m_title_id != 0)
                {
                    m_aot_tier->SetApplication(m_title_id, m_title_version);
                }
            }
            core->SetAotTier(m_aot_tier);
        }
#endif
        return core;
    }
    return new ArmDynarmic32(system, usesWallClock, process, m_monitor, coreIndex);
}

void CpuInterface::RegisterCodeModule(uint64_t code_base, uint64_t code_size, const uint8_t * code_bytes, uint32_t code_bytes_size)
{
#if defined(_M_X64) || defined(__x86_64__)
    if (!CanUseAot() || code_size == 0)
    {
        return;
    }
    if (!code_bytes || code_bytes_size != code_size)
    {
        return; // A size alone cannot identify cached executable code.
    }
    const NxCpu::Aot::AotModuleKey key = NxCpu::Aot::MakeModuleKey(code_bytes, code_bytes_size, code_base);
    NxCpu::Aot::CallTargets targets = NxCpu::Aot::IndexCallTargets(code_bytes, code_bytes_size);
    std::lock_guard lock(m_aot_mutex);
    if (m_aot_tier && !m_aot_tier->IsShutdown())
    {
        (void)m_aot_tier->RegisterModule(code_base, code_size, key, std::move(targets));
    }
    else
    {
        m_pending_aot_modules.push_back(PendingAotModule{code_base, code_size, key.build_id, key.nso_hash, std::move(targets)});
    }
#else
    (void)code_base;
    (void)code_size;
    (void)code_bytes;
    (void)code_bytes_size;
#endif
}

void CpuInterface::SetApplication(uint64_t title_id, const char * display_version)
{
#if defined(_M_X64) || defined(__x86_64__)
    std::lock_guard lock(m_aot_mutex);
    m_title_id = title_id;
    m_title_version = display_version ? display_version : "";
    if (m_aot_tier)
    {
        m_aot_tier->SetApplication(m_title_id, m_title_version);
    }
#else
    (void)title_id;
    (void)display_version;
#endif
}

uint64_t CpuInterface::ExportAotRecipes(uint64_t title_id, const char * display_version, const char * pack_path)
{
#if defined(_M_X64) || defined(__x86_64__)
    if (!pack_path || !*pack_path)
    {
        return 0;
    }
    return NxCpu::Aot::ExportRecipePack(AotCacheDir(), title_id, display_version ? display_version : "", std::filesystem::u8path(pack_path));
#else
    (void)title_id;
    (void)display_version;
    (void)pack_path;
    return 0;
#endif
}

int64_t CpuInterface::ImportAotRecipes(const char * pack_path, uint64_t title_id)
{
#if defined(_M_X64) || defined(__x86_64__)
    if (!pack_path || !*pack_path)
    {
        return NxCpu::Aot::kImportInvalid;
    }
    return NxCpu::Aot::ImportRecipePack(AotCacheDir(), std::filesystem::u8path(pack_path), nullptr, title_id);
#else
    (void)pack_path;
    (void)title_id;
    return -1;
#endif
}

void CpuInterface::UnregisterCodeModule(uint64_t code_base, uint64_t code_size)
{
#if defined(_M_X64) || defined(__x86_64__)
    if (code_size == 0)
    {
        return;
    }
    std::lock_guard lock(m_aot_mutex);
    if (m_aot_tier && !m_aot_tier->IsShutdown())
    {
        m_aot_tier->UnregisterModule(code_base, code_size);
    }
    std::erase_if(m_pending_aot_modules, [code_base](const PendingAotModule & mod) { return mod.code_base == code_base; });
#else
    (void)code_base;
    (void)code_size;
#endif
}

IRuntimeCodePatch* CpuInterface::CreateRuntimeCodePatch(const uint8_t* text, uint32_t size, uint64_t atomic_table)
{
#if defined(NXEMU_HAS_NCE)
    if (g_settings && g_settings->GetBool(NXCpuSetting::NceEnabled) && text && size && !(size & 3))
    {
        const uint32_t max_svc_id = static_cast<uint32_t>(g_settings->GetInt(NXCpuSetting::NceMaxSvcId));
        return new RuntimeCodePatch(text, size, atomic_table, max_svc_id);
    }
#else
    (void)text;
    (void)size;
    (void)atomic_table;
#endif
    return nullptr;
}
