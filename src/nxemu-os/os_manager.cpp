#include "os_manager.h"
#include "module_common/log.h"
#include "profile_image_writer.h"
#include "core/core_timing.h"
#include "core/cpu_manager.h"
#include "core/device_memory.h"
#include "core/hle/kernel/hle_zstd.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/window_system.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/frame_step.h"
#include "core/memory/cheat_text_parser.h"
#include "core/perf_stats.h"
#include "os_settings.h"
#include "os_settings_identifiers.h"
#include "yuzu_common/fs/path_util.h"
#include "common/hex_util.h"
#include <array>
#include <cstdint>
#include "yuzu_common/string_util.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#ifdef ANDROID
#include <jni.h>
#endif
#include <nxemu-core/settings/identifiers.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <chrono>
#include <fmt/ranges.h>
#include <string>
#include <thread>
#include <vector>

#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
namespace Kernel
{
// Capture only on explicit request after a hang. Never read a running JIT's registers.
class KernelStateSnapshot
{
    struct ThreadRow
    {
        uint64_t id{}, owner{}, affinity{}, last_scheduled{}, argument{}, tls{};
        uint64_t lock_owner{}, address{}, condvar{}, svc_count{}, svc_arg0{}, svc_arg1{};
        int64_t deadline{};
        int32_t priority{}, base_priority{}, active_core{}, wait_reason{};
        uint32_t state{}, wait_result{}, svc_id{};
        bool context_available{}, in_svc{};
        CpuThreadContext context{};
        std::vector<KThread::DiagnosticEvent> events;
        uint64_t event_count{};
    };
    struct CoreRow
    {
        uint64_t current{}, highest{}, pinned{}, virtual_ticks{}, virtual_deadline{};
        bool needs_scheduling{};
        std::vector<uint64_t> scheduled, suggested;
    };
    static uint64_t Id(const KThread* thread) { return thread ? thread->GetThreadId() : 0; }

public:
    static void Dump(KernelCore& kernel, KProcess& process)
    {
        std::vector<ThreadRow> threads;
        std::array<CoreRow, Hardware::NUM_CPU_CORES> cores;
        int64_t now{}, wakeup{}, next_task{};
        bool update_needed{};
        {
            // Match the process-list -> scheduler -> timer lock order used by the kernel.
            // List ownership prevents a thread from being destroyed during the snapshot.
            KScopedLightLock list_lock{process.GetListLock()};
            KScopedSchedulerLock scheduler_lock{kernel};
            auto& global = kernel.GlobalSchedulerContext();
            auto& timer = kernel.HardwareTimer();
            KScopedSpinLock timer_lock{timer.GetLock()};
            now = timer.GetTick();
            wakeup = timer.m_wakeup_time;
            next_task = timer.m_next_task ? timer.m_next_task->GetTime() : 0;
            update_needed = global.m_scheduler_update_needed.load();
            for (int32_t core = 0; core < static_cast<int32_t>(cores.size()); ++core)
            {
                auto& scheduler = kernel.Scheduler(core);
                auto& row = cores[core];
                row.current = Id(scheduler.GetSchedulerCurrentThread());
                row.highest = Id(scheduler.m_state.highest_priority_thread.load(std::memory_order_acquire));
                row.pinned = Id(process.GetPinnedThread(core));
                row.needs_scheduling = scheduler.m_state.needs_scheduling.load();
                row.virtual_ticks = kernel.System().CoreTiming().GetGlobalTimeNs().count();
                row.virtual_deadline = 0;
                auto& queue = global.m_priority_queue;
                for (auto* thread = queue.GetScheduledFront(core); thread;
                     thread = queue.GetScheduledNext(core, thread))
                    row.scheduled.push_back(Id(thread));
                for (auto* thread = queue.GetSuggestedFront(core); thread;
                     thread = queue.GetSuggestedNext(core, thread))
                    row.suggested.push_back(Id(thread));
            }
            for (auto& thread : process.GetThreadList())
            {
                ThreadRow row;
                row.id = thread.GetThreadId();
                row.owner = process.GetProcessId();
                row.state = static_cast<uint32_t>(thread.GetRawState());
                row.priority = thread.GetPriority();
                row.base_priority = thread.GetBasePriority();
                row.active_core = thread.GetActiveCore();
                row.affinity = thread.GetAffinityMask().GetAffinityMask();
                row.last_scheduled = thread.GetLastScheduledTick();
                row.argument = thread.GetArgument();
                row.tls = thread.GetTlsAddress().GetValue();
                row.svc_count = thread.diagnostic_svc_count.load(std::memory_order_relaxed);
                row.svc_id = thread.diagnostic_svc_id.load(std::memory_order_relaxed);
                row.svc_arg0 = thread.diagnostic_svc_arg0.load(std::memory_order_relaxed);
                row.svc_arg1 = thread.diagnostic_svc_arg1.load(std::memory_order_relaxed);
                row.in_svc = thread.diagnostic_in_svc.load(std::memory_order_relaxed);
                {
                    std::scoped_lock history_lock{thread.diagnostic_event_guard};
                    row.event_count = thread.diagnostic_event_count;
                    const auto count = std::min<uint64_t>(row.event_count, thread.diagnostic_events.size());
                    for (uint64_t i = row.event_count - count; i < row.event_count; ++i)
                        row.events.push_back(thread.diagnostic_events[i % thread.diagnostic_events.size()]);
                }
                if (thread.GetState() == ThreadState::Waiting)
                {
                    row.wait_reason = static_cast<int32_t>(thread.GetWaitReasonForDebugging());
                    row.wait_result = thread.GetWaitResult().raw;
                    row.lock_owner = Id(thread.GetLockOwner());
                    row.address = thread.GetAddressKey().GetValue();
                    row.condvar = thread.GetConditionVariableKey();
                    row.deadline = thread.GetTime();
                }
                // Never wait for a context: its owner may need the scheduler lock we hold.
                std::unique_lock context_lock{thread.m_context_guard, std::try_to_lock};
                if (context_lock.owns_lock())
                {
                    row.context = thread.GetContext();
                    row.context_available = true;
                }
                threads.push_back(row);
            }
        }
        // Formatting and log I/O happen after releasing all kernel locks.
        LOG_INFO(Kernel, "KernelSnapshot BEGIN program={:016X} process={} multicore={} now_ns={} timer_wakeup_ns={} next_task_ns={} update_needed={}",
                 process.GetProgramId(), process.GetProcessId(), kernel.IsMulticore(), now, wakeup, next_task, update_needed);
        for (size_t core = 0; core < cores.size(); ++core)
        {
            const auto& row = cores[core];
            LOG_INFO(Kernel, "KernelSnapshot core={} current={} highest={} pinned={} needs_scheduling={} scheduled=[{}] suggested=[{}]",
                     core, row.current, row.highest, row.pinned, row.needs_scheduling,
                     fmt::join(row.scheduled, ","), fmt::join(row.suggested, ","));
            LOG_INFO(Kernel, "KernelSnapshot core={} virtual_ticks={} virtual_ipc_deadline={}",
                     core, row.virtual_ticks, row.virtual_deadline);
        }
        for (const auto& row : threads)
        {
            LOG_INFO(Kernel, "KernelSnapshot thread={} process={} state={:#x} priority={} base_priority={} active_core={} affinity={:#x} arg={:#x} tls={:#x} last_scheduled_cntpct={} wait_reason={} lock_owner={} address={:#x} condvar={:#x} deadline_ns={} wait_result={:#x}",
                     row.id, row.owner, row.state, row.priority, row.base_priority, row.active_core,
                     row.affinity, row.argument, row.tls, row.last_scheduled, row.wait_reason,
                     row.lock_owner, row.address, row.condvar, row.deadline, row.wait_result);
            // Independent atomic samples: arguments may straddle two calls on a running thread.
            LOG_INFO(Kernel, "KernelSnapshot thread={} sampled_svc_count={} sampled_svc={:#x} sampled_x0={:#x} sampled_x1={:#x} sampled_in_svc={}",
                     row.id, row.svc_count, row.svc_id, row.svc_arg0, row.svc_arg1, row.in_svc);
            if (row.context_available)
            {
                LOG_INFO(Kernel, "KernelSnapshot thread={} saved_pc={:#x} saved_lr={:#x} saved_sp={:#x} saved_x0={:#x} saved_x1={:#x} saved_x19={:#x} saved_x20={:#x}",
                         row.id, row.context.pc, row.context.lr, row.context.sp, row.context.r[0],
                         row.context.r[1], row.context.r[19], row.context.r[20]);
                LOG_INFO(Kernel, "KernelSnapshot thread={} saved_x21={:#x} saved_x22={:#x} saved_x23={:#x} saved_x24={:#x} saved_x25={:#x} saved_x26={:#x} saved_x27={:#x} saved_x28={:#x}",
                         row.id, row.context.r[21], row.context.r[22], row.context.r[23], row.context.r[24],
                         row.context.r[25], row.context.r[26], row.context.r[27], row.context.r[28]);
            }
            else
            {
                LOG_INFO(Kernel, "KernelSnapshot thread={} saved_context=unavailable (context owned by a core)", row.id);
            }
            LOG_INFO(Kernel, "KernelHistory thread={} events_total={} events_retained={} kinds=0:run,1:svc_enter,2:svc_return,3:ipc_wait,4:ipc_reply,7:hle_enter,8:hle_return; times=host_steady_ns", row.id, row.event_count, row.events.size());
            for (const auto& event : row.events)
            {
                const auto& v = event.values;
                LOG_INFO(Kernel, "KernelHistory thread={} time_ns={} kind={} v0={:#x} v1={:#x} v2={:#x} v3={:#x} v4={:#x} v5={:#x} v6={:#x} v7={:#x} jit_ns={} translate_ns={} optimize_ns={} emit_ns={} blocks={} interrupt_ns={} halt_lookup={:#x} halt_entry={:#x} guest_entered={}",
                    row.id, event.time_ns, event.kind, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
                    event.jit.compile_ns, event.jit.translate_ns, event.jit.optimize_ns, event.jit.emit_ns,
                    event.jit.compiled_blocks, event.jit.interrupt_ns, event.jit.halt_before_lookup, event.jit.halt_before_entry, event.jit.guest_entered);
            }
        }
        LOG_INFO(Kernel, "KernelSnapshot END threads={} state=0:init,1:waiting,2:runnable,3:terminated; suspend_bits=0x3f0; wait_reason=0:none,1:sleep,2:ipc,3:sync,4:condvar,5:arbiter,6:suspended", threads.size());
    }
};
}
#endif

void OSManager::DumpKernelState()
{
#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
    if (!IsPoweredOn() || IsShuttingDown() || !m_applicationProcess) return;
    RegisterHostThread();
    Kernel::KernelStateSnapshot::Dump(m_coreSystem.Kernel(), *m_applicationProcess);
#endif
}

namespace
{
    constexpr char ACC_SAVE_AVATORS_BASE_PATH[] = "system/save/8000000000000010/su/avators";

    bool FillHostProfileInfo(const Service::Account::ProfileManager & manager, std::size_t index, HostProfileInfo * out_profile)
    {
        if (out_profile == nullptr)
        {
            return false;
        }

        const auto uuid = manager.GetUser(index);
        if (!uuid)
        {
            return false;
        }

        Service::Account::ProfileBase profile{};
        if (!manager.GetProfileBase(*uuid, profile))
        {
            return false;
        }

        std::memcpy(out_profile->uuid, profile.user_uuid.uuid.data(), HOST_PROFILE_UUID_SIZE);
        const std::string username = Common::StringFromFixedZeroTerminatedBuffer((const char *)profile.username.data(), profile.username.size());
        std::memset(out_profile->username, 0, sizeof(out_profile->username));
        std::strncpy(out_profile->username, username.c_str(), HOST_PROFILE_USERNAME_SIZE);
        return true;
    }

    std::filesystem::path ProfileImageFilesystemPath(const Common::UUID & uuid)
    {
        return Common::FS::GetYuzuPath(Common::FS::YuzuPath::NANDDir) / ACC_SAVE_AVATORS_BASE_PATH / (uuid.FormattedString() + ".jpg");
    }
}

extern IModuleSettings * g_settings;

OSManager::OSManager(ISystemModules & modules) :
    m_modules(modules),
    m_coreSystem(modules),
    m_applicationProcess(nullptr),
    m_programIndex(0),
    m_previousProgramIndex(-1),
    m_launchType(ApplicationLaunchType::FrontendInitiated)
{
}

OSManager::~OSManager()
{
    g_settings->UnregisterCallback(NXOsSetting::GameDockedMode, DockedModeChanged, this);
    if (m_applicationProcess != nullptr)
    {
        m_applicationProcess->Close();
        m_applicationProcess = nullptr;
    }
}

void OSManager::DockedModeChanged(const char *, void * userData)
{
    auto & system = static_cast<OSManager *>(userData)->m_coreSystem;
    if (system.IsPoweredOn() && !system.IsShuttingDown())
    {
        system.GetAppletManager().OperationModeChanged();
    }
}

void OSManager::SystemReady(IFunctionHooks & functionHooks)
{
    if (g_settings->GetBool(NXOsSetting::GameNativeZstd))
    {
        Kernel::HleZstd::HookFunctions(functionHooks, m_coreSystem);
    }
}

void OSManager::EmulationStarting()
{
    {
        std::scoped_lock lock(m_backgroundMutex);
        m_backgroundNotified = false;
    }
    g_settings->SetBool(NXOsSetting::UseSpeedLimit, true);
    g_settings->SetBool(NXOsSetting::UncappedPresent, false);

    if (m_emuThread && m_emuThread->AwaitingRelease())
    {
        m_emuThread->Release();
        return;
    }
    m_emuThread = std::make_unique<EmuThread>(m_coreSystem, m_applicationProcess);
    m_emuThread->Start();
}

void OSManager::StartEmulationThread(EmulationPrepareCallback prepare, void * userData)
{
    m_emuThread = std::make_unique<EmuThread>(m_coreSystem, m_applicationProcess);
    m_emuThread->StartPrepared(prepare, userData);
}

void OSManager::EmulationStopping(bool wait)
{
    NotifyApplicationBackgroundedBeforeShutdown();
    g_settings->SetBool(NXOsSetting::UseSpeedLimit, true);
    g_settings->SetBool(NXOsSetting::UncappedPresent, false);
    g_settings->SetBool(NXCoreSetting::Is64BitProgram, false);
    g_settings->SetBool(NXCoreSetting::Has36BitAddressSpace, false);
    g_settings->SetBool(NXCoreSetting::Has39BitAddressSpace, false);

    if (m_emuThread)
    {
        m_coreSystem.SetShuttingDown(true);
        if (m_coreSystem.IsPoweredOn())
        {
            m_coreSystem.SetExitRequested(true);
            m_coreSystem.GetAppletManager().RequestExit();
        }
        m_emuThread->Stop();
        if (wait)
        {
            m_emuThread.reset();
        }
    }
}

void OSManager::NotifyApplicationBackgroundedBeforeShutdown()
{
    std::scoped_lock lock(m_backgroundMutex);
    if (m_backgroundNotified || !m_emuThread || !m_emuThread->HasStarted() ||
        !m_coreSystem.IsPoweredOn() ||
        m_coreSystem.IsShuttingDown())
    {
        return;
    }
    const auto state = static_cast<EmulationState>(g_settings->GetInt(NXCoreSetting::EmulationState));
    // The module manager has already set Stopping before calling EmulationStopping().
    if (state != EmulationState::Running && state != EmulationState::Paused &&
        state != EmulationState::Stopping)
    {
        return;
    }
    auto & windowSystem = m_coreSystem.GetAppletManager().GetWindowSystem();
    if (!windowSystem.OnApplicationBackgrounded())
    {
        return;
    }
    m_backgroundNotified = true;

    // A paused title must be able to consume the notification and commit its save index.
    if (!m_emuThread->IsRunning())
    {
        m_emuThread->SetRunning(true);
    }
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(350);
    while (windowSystem.IsApplicationFocusStateChangedPending() && steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(milliseconds(5));
    }
    const bool consumed = !windowSystem.IsApplicationFocusStateChangedPending();

    // The game writes its save asynchronously after it consumes the event, and Commit() does not
    // journal, so stopping mid-write truncates the file. Give the write time to start, then wait
    // until file system changes have been quiet for a while, bounded so a stop cannot hang.
    const auto minimumWait = consumed ? milliseconds(150) : milliseconds(0);
    const auto quietPeriod = milliseconds(100);
    const auto maximumWait = seconds(2);
    const auto settleStart = steady_clock::now();
    uint64_t lastWriteCount = Service::FileSystem::GetFileSystemWriteCount();
    auto lastWrite = settleStart;
    for (;;)
    {
        const auto now = steady_clock::now();
        const uint64_t writeCount = Service::FileSystem::GetFileSystemWriteCount();
        if (writeCount != lastWriteCount)
        {
            lastWriteCount = writeCount;
            lastWrite = now;
        }
        if (now - settleStart >= maximumWait ||
            (now - settleStart >= minimumWait && now - lastWrite >= quietPeriod))
        {
            break;
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
}

bool OSManager::Initialize(void)
{
    // The operating system reads the controllers through the input interface, it has to be the version it was built against
    const uint16_t inputVersion = m_modules.Input().Version();
    if (inputVersion != MODULE_INPUT_SPECS_VERSION)
    {
        LOG_ERROR(Core, "Input module version 0x{:04X} is not supported, expected 0x{:04X}", inputVersion, MODULE_INPUT_SPECS_VERSION);
        return false;
    }
    g_settings->RegisterCallback(NXOsSetting::GameDockedMode, DockedModeChanged, this);
    m_coreSystem.Initialize();
    m_coreSystem.HIDCore().ApplyPlayerSettings();
    return true;
}

void OSManager::ShutDown()
{
    NotifyApplicationBackgroundedBeforeShutdown();
    m_coreSystem.SetShuttingDown(true);
    if (m_coreSystem.IsPoweredOn())
    {
        m_coreSystem.SetExitRequested(true);
        m_coreSystem.GetAppletManager().RequestExit();
    }
    m_emuThread->SetRunning(true);
}

bool OSManager::IsShuttingDown() const
{
    return m_coreSystem.IsShuttingDown();
}

bool OSManager::IsPoweredOn() const
{
    return m_coreSystem.IsPoweredOn();
}

void OSManager::ShutdownMainProcess()
{
    m_coreSystem.ShutdownMainProcess();
}

bool OSManager::SetupCurrentProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl)
{
    if (m_applicationProcess == nullptr)
    {
        // Not for an applet: the application keeps running under it and reading its patch pages
        m_coreSystem.FrameStep().Reset();
        return CreateApplicationProcess(codeSize, metaData, aslr_space_start, baseAddress, processID, is_hbl);
    }
    Kernel::KProcess * const current = m_coreSystem.CurrentProcess();
    if (current == nullptr)
    {
        UNIMPLEMENTED();
        return false;
    }
    if (current->LoadFromMetadata(metaData, codeSize, aslr_space_start, is_hbl).IsError())
    {
        return false;
    }
    processID = current->GetProcessId();
    baseAddress = current->GetEntryPoint().GetValue();
    return true;
}

IKernelProcess * OSManager::CurrentProcess()
{
    Kernel::KProcess * current = m_coreSystem.CurrentProcess();
    if (current != nullptr)
    {
        return current;
    }
    return m_applicationProcess;
}

bool OSManager::CreateApplicationProcess(uint64_t codeSize, const IProgramMetadata & metaData, uint64_t aslr_space_start, uint64_t & baseAddress, uint64_t & processID, bool is_hbl)
{
    if (m_applicationProcess != nullptr)
    {
        return false;
    }
    m_coreSystem.InitializeKernel(metaData.Is64BitProgram(), metaData.GetTitleID());
    Kernel::KernelCore & kernel = m_coreSystem.Kernel();
    m_applicationProcess = Kernel::KProcess::Create(kernel);
    if (m_applicationProcess == nullptr)
    {
        return false;
    }
    Kernel::KProcess::Register(kernel, m_applicationProcess);
    kernel.AppendNewProcess(m_applicationProcess);
    kernel.MakeApplicationProcess(m_applicationProcess);

    if (m_applicationProcess->LoadFromMetadata(metaData, codeSize, aslr_space_start, is_hbl).IsError())
    {
        return false;
    }

    auto params = Service::AM::FrontendAppletParameters{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
        .launch_type = m_launchType == ApplicationLaunchType::ApplicationInitiated
                           ? Service::AM::LaunchType::ApplicationInitiated
                           : Service::AM::LaunchType::FrontendInitiated,
        .program_index = m_programIndex,
        .previous_program_index = m_previousProgramIndex,
    };
    params.program_id = metaData.GetTitleID();
    m_coreSystem.GetAppletManager().CreateAndInsertByFrontendAppletParameters(
        m_applicationProcess->GetProcessId(), params, m_applicationProcess);

    m_programIndex = 0;
    m_previousProgramIndex = -1;
    m_launchType = ApplicationLaunchType::FrontendInitiated;

    processID = m_applicationProcess->GetProcessId();
    baseAddress = m_applicationProcess->GetEntryPoint().GetValue();
    return true;
}

void OSManager::StartApplicationProcess(int32_t priority, int64_t stackSize, uint32_t version, StorageId baseGameStorageId, StorageId updateStorageId, uint8_t * nacpData, uint32_t nacpDataLen)
{
#if NXEMU_ENABLE_PERF_CAPTURE_INSTRUMENTATION
    std::string display_version;
    // RawNACP starts with 16 language entries of 0x300 bytes each. The
    // version string follows the fixed 0x60-byte header after those entries.
    constexpr std::size_t version_offset = 0x3060;
    constexpr std::size_t version_size = 0x10;
    if (nacpData && nacpDataLen >= version_offset + version_size) {
        const auto* begin = reinterpret_cast<const char*>(nacpData + version_offset);
        display_version.assign(begin, std::find(begin, begin + version_size, '\0'));
    }
    m_performanceCapture.SetGameVersion(version, std::move(display_version));
#endif
    m_coreSystem.AddGlueRegistrationForProcess(*m_applicationProcess, version, baseGameStorageId, updateStorageId, nacpData, nacpDataLen);
    m_applicationProcess->Run(priority, stackSize);
    m_coreSystem.StartCheats();
    m_coreSystem.GetAppletManager().NotifyAppletStarted(m_applicationProcess->GetProcessId());
}

bool OSManager::LoadCheats(uint64_t process_id, const uint8_t build_id[32],
                           uint64_t main_address, uint64_t main_size,
                           const CheatFileText * files, uint32_t count, bool reload)
{
    std::vector<Core::Memory::CheatEntry> cheats;
    size_t opcode_count = 0;
    for (size_t i = 0; i < count; ++i)
    {
        const CheatFileText & file = files[i];
        std::vector<Core::Memory::CheatEntry> entries = Core::Memory::ParseCheatText({file.text, file.size});
        if (entries.empty())
        {
            LOG_WARNING(CheatEngine, "Ignoring malformed cheat file {}", file.name);
            if (reload)
            {
                return false;
            }
            continue;
        }
        size_t file_opcodes = 0;
        for (const Core::Memory::CheatEntry & entry : entries)
        {
            file_opcodes += entry.definition.opcodes.size();
        }
        if (entries.size() > Core::Memory::MaxCheatEntries - cheats.size() ||
            file_opcodes > Core::Memory::MaxCheatProgramOpcodes - opcode_count)
        {
            LOG_WARNING(CheatEngine, "Ignoring cheat file {}: combined program is too large", file.name);
            if (reload)
            {
                return false;
            }
            continue;
        }
        opcode_count += file_opcodes;
        std::vector<std::string_view> disabled;
        for (std::string_view names = file.disabled != nullptr ? file.disabled : ""; !names.empty();)
        {
            const size_t end = std::min(names.find('\n'), names.size());
            if (end != 0)
            {
                disabled.push_back(names.substr(0, end));
            }
            names.remove_prefix(std::min(end + 1, names.size()));
        }
        for (Core::Memory::CheatEntry & entry : entries)
        {
            if (entry.definition.opcodes.empty())
            {
                continue;
            }
            // Master codes set up the other cheats and always run, as in Atmosphere.
            entry.enabled = entry.is_master ||
                std::find(disabled.begin(), disabled.end(), entry.definition.readable_name) == disabled.end();
            entry.source = file.source != nullptr ? file.source : "";
            entry.cheat_id = static_cast<uint32_t>(cheats.size());
            cheats.push_back(std::move(entry));
        }
    }
    Core::System::CurrentBuildProcessID id{};
    std::copy_n(build_id, id.size(), id.begin());
    if (!cheats.empty() || reload)
    {
        LOG_INFO(CheatEngine, "Submitting {} cheat entries for main NSO build {}",
                 cheats.size(), Common::HexToString(std::span{id}.first<8>()));
    }
    return m_coreSystem.RegisterCheatList(process_id, std::move(cheats), id, main_address, main_size);
}

void OSManager::VisitCheats(CheatEntryVisitor visitor, void * context)
{
    m_coreSystem.VisitCheats(visitor, context);
}

bool OSManager::SetCheatEnabled(uint32_t id, bool enabled)
{
    return m_coreSystem.SetCheatEnabled(id, enabled);
}

bool OSManager::LoadModule(const IModuleInfo & module, uint64_t baseAddress)
{
    Kernel::KProcess * const process = m_coreSystem.CurrentProcess() != nullptr ? m_coreSystem.CurrentProcess() : m_applicationProcess;
    if (process == nullptr)
    {
        return false;
    }
    process->LoadModule(module, baseAddress);
    return true;
}

IDeviceMemory & OSManager::DeviceMemory(void)
{
    return m_coreSystem.DeviceMemory();
}

void OSManager::GatherGPUDirtyMemory(ICacheInvalidator * invalidator)
{
    m_coreSystem.GatherGPUDirtyMemory(invalidator);
}

void OSManager::GatherGPUDirtyMemoryForReadback(ICacheInvalidator * invalidator)
{
    m_coreSystem.GatherGPUDirtyMemory(invalidator, false);
}

uint64_t OSManager::GetGPUTicks()
{
    return m_coreSystem.CoreTiming().GetGPUTicks();
}

uint64_t OSManager::GetProgramId()
{
    return m_coreSystem.ApplicationProcess()->GetProgramId();
}

bool OSManager::GetExitLocked() const
{
    return m_coreSystem.GetExitLocked();
}

void OSManager::GameFrameEnd()
{
    m_coreSystem.GetPerfStats().EndGameFrame();
}

void OSManager::RegisterHostThread()
{
    m_coreSystem.RegisterHostThread();
}

IEmulatedController & OSManager::GetEmulatedController(NpadIdType index)
{
    return *m_coreSystem.HIDCore().GetEmulatedController(index);
}

NpadStyleSet OSManager::GetSupportedStyleTag() const
{
    return m_coreSystem.HIDCore().GetSupportedStyleTag().raw;
}

PerfStatsResults OSManager::GetAndResetPerfStats()
{
    return m_coreSystem.GetAndResetPerfStats();
}

uint64_t OSManager::DuplicateResidentMemory()
{
    return m_coreSystem.DeviceMemory().DuplicateResidentBytes();
}

void OSManager::MeasureGameFrames(bool measure)
{
    m_coreSystem.GetPerfStats().MeasureGameFrames(measure);
}

uint32_t OSManager::GameFrameTimes(float * times, uint32_t maxCount)
{
    return m_coreSystem.GetPerfStats().GameFrameTimes(times, maxCount);
}

PerformanceCaptureSharedState& OSManager::GetPerformanceCaptureSharedState()
{
    return m_performanceCapture.SharedState();
}

void OSManager::SetPerformanceCaptureDevice(const char * model, const char * driver)
{
    m_performanceCapture.SetDevice(model, driver);
}

bool OSManager::IsPerformanceCaptureActive() const
{
    return m_performanceCapture.IsActive();
}

bool OSManager::StartPerformanceCapture(const PerformanceCaptureConfig & config)
{
    if (!m_coreSystem.IsPoweredOn() || IsEmulationPaused()) return false;
    auto effective_config = config;
    effective_config.cpu_hle_synchronization_active = m_coreSystem.CoreTiming().CpuHleSynchronizationEnabled();
    return m_performanceCapture.Start(GetProgramId(), effective_config, [this] { return m_coreSystem.CoreTiming().GetGlobalTimeUs(); });
}

bool OSManager::StopPerformanceCapture(char * output_path, uint32_t output_path_size)
{
    std::string path;
    if (!m_performanceCapture.Stop(
            [this] { return m_coreSystem.CoreTiming().GetGlobalTimeUs(); }, path))
    {
        return false;
    }
    if (output_path != nullptr && output_path_size != 0)
    {
        const std::size_t copy_size = std::min<std::size_t>(path.size(), output_path_size - 1);
        std::memcpy(output_path, path.data(), copy_size);
        output_path[copy_size] = '\0';
    }
    return true;
}

void OSManager::InvalidatePerformanceCapture(PerformanceInvalidation reason)
{
    m_performanceCapture.SharedState().Invalidate(reason);
}

void OSManager::SetEmulationPaused(bool paused)
{
    if (paused) InvalidatePerformanceCapture(PerformanceInvalidation::Paused);
    if (!m_emuThread)
    {
        return;
    }
    m_emuThread->SetRunning(!paused);
    if (m_coreSystem.IsPoweredOn())
    {
        m_coreSystem.GetPerfStats().RestartGameFrames();
    }
}

bool OSManager::IsEmulationPaused() const
{
    if (!m_emuThread)
    {
        return false;
    }
    return !m_emuThread->IsRunning();
}

void OSManager::SetFrontendApplets(ICabinetApplet * cabinet, IControllerApplet * controller, IErrorApplet * error, IMiiEditApplet * mii_edit, IParentalControlsApplet * parental_controls, IPhotoViewerApplet * photo_viewer, IProfileSelectApplet * profile_select, ISoftwareKeyboardApplet * software_keyboard, IWebBrowserApplet * web_browser)
{
    Service::AM::Frontend::FrontendAppletSet applets{};
    applets.cabinet = cabinet;
    applets.controller = controller;
    applets.error = error;
    applets.mii_edit = mii_edit;
    applets.parental_controls = parental_controls;
    applets.photo_viewer = photo_viewer;
    applets.profile_select = profile_select;
    applets.software_keyboard = software_keyboard;
    applets.web_browser = web_browser;
    m_coreSystem.SetFrontendAppletSet(std::move(applets));
}

uint32_t OSManager::GetProfileCount() const
{
    Service::Account::ProfileManager manager;
    return (uint32_t)manager.GetUserCount();
}

bool OSManager::GetProfile(uint32_t index, HostProfileInfo * out_profile) const
{
    Service::Account::ProfileManager manager;
    return FillHostProfileInfo(manager, index, out_profile);
}

bool OSManager::CreateProfile(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], const char * username_utf8, HostProfileInfo * out_profile)
{
    if (uuid_bytes == nullptr || username_utf8 == nullptr || username_utf8[0] == '\0')
    {
        return false;
    }

    Service::Account::ProfileManager manager;
    if (manager.GetUserCount() >= Service::Account::MAX_USERS)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};
    if (uuid.IsInvalid() || manager.UserExists(uuid))
    {
        return false;
    }

    if (manager.CreateNewUser(uuid, std::string(username_utf8)).IsError())
    {
        return false;
    }

    manager.WriteUserSaveFile();
    if (out_profile == nullptr)
    {
        return true;
    }

    const auto index = manager.GetUserIndex(uuid);
    return index && FillHostProfileInfo(manager, *index, out_profile);
}

bool OSManager::RenameProfile(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], const char * username_utf8)
{
    if (uuid_bytes == nullptr || username_utf8 == nullptr || username_utf8[0] == '\0')
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    Service::Account::ProfileBase profile{};
    if (!manager.GetProfileBase(uuid, profile))
    {
        return false;
    }

    const std::string username(username_utf8);
    profile.username.fill(0);
    std::copy_n(username.begin(), std::min(username.size(), profile.username.size()), profile.username.begin());

    if (!manager.SetProfileBase(uuid, profile))
    {
        return false;
    }

    manager.WriteUserSaveFile();
    return true;
}

bool OSManager::RemoveProfile(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE])
{
    if (uuid_bytes == nullptr)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    if (manager.GetUserCount() < 2 || !manager.RemoveUser(uuid))
    {
        return false;
    }

    manager.WriteUserSaveFile();
    return true;
}

bool OSManager::SetProfileImage(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], const uint8_t * image_data, uint32_t image_size)
{
    if (uuid_bytes == nullptr || image_data == nullptr || image_size == 0)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    if (!manager.UserExists(uuid))
    {
        return false;
    }

    return WriteProfileJpegFromMemory(image_data, image_size, ProfileImageFilesystemPath(uuid));
}

bool OSManager::GetProfileImagePath(const uint8_t uuid_bytes[HOST_PROFILE_UUID_SIZE], char * out_path, uint32_t out_path_size) const
{
    if (uuid_bytes == nullptr || out_path == nullptr || out_path_size == 0)
    {
        return false;
    }

    std::array<uint8_t, HOST_PROFILE_UUID_SIZE> uuid_array{};
    std::memcpy(uuid_array.data(), uuid_bytes, HOST_PROFILE_UUID_SIZE);
    const Common::UUID uuid{uuid_array};

    Service::Account::ProfileManager manager;
    if (!manager.UserExists(uuid))
    {
        return false;
    }

    const std::filesystem::path imagePath = ProfileImageFilesystemPath(uuid);
    std::error_code ec;
    if (!std::filesystem::exists(imagePath, ec) || ec)
    {
        out_path[0] = '\0';
        return true;
    }

    const std::string path = Common::FS::PathToUTF8String(imagePath);
    if (path.size() + 1 > out_path_size)
    {
        return false;
    }

    std::memcpy(out_path, path.c_str(), path.size() + 1);
    return true;
}

void OSManager::SetApplicationLaunchParameters(int32_t program_index, int32_t previous_program_index, ApplicationLaunchType launch_type)
{
    m_programIndex = program_index;
    m_previousProgramIndex = previous_program_index;
    m_launchType = launch_type;
}

void OSManager::RegisterExecuteProgramCallback(ExecuteProgramCallback callback, void * userData)
{
    m_coreSystem.RegisterExecuteProgramCallback(callback, userData);
}

void OSManager::RegisterExitCallback(ExitCallback callback, void * userData)
{
    m_coreSystem.RegisterExitCallback(callback, userData);
}

void OSManager::ExportUserChannel(UserChannelEntryCallback callback, void * userData)
{
    if (callback == nullptr)
    {
        return;
    }
    for (const auto & entry : m_coreSystem.GetUserChannel())
    {
        callback(entry.data(), (uint32_t)entry.size(), userData);
    }
}

void OSManager::PushUserChannelEntry(const uint8_t * data, uint32_t size)
{
    if (data == nullptr || size == 0)
    {
        m_coreSystem.GetUserChannel().emplace_back();
        return;
    }
    m_coreSystem.GetUserChannel().emplace_back(data, data + size);
}

void OSManager::SetFrameStepAddress(uint64_t address)
{
    m_coreSystem.FrameStep().AddAddress(m_coreSystem.ApplicationMemory(), address);
}
