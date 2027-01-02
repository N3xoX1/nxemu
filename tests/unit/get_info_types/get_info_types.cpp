// SPDX-License-Identifier: GPL-2.0-or-later
// svcGetInfo types 29 to 33, asked of the production kernel by a process whose metadata has a remote
// memory size and by one whose metadata has none, and the kernel calls a program makes with the answers.
#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/kernel/svc_results.h"
#include <cstdio>
#include <cstdlib>
#include <nxemu-gpureplay/stub_modules.h>
#include <nxemu-module-spec/input.h>

extern IModuleSettings * g_settings;

namespace
{
using Kernel::Svc::Handle;
using Kernel::Svc::InfoType;

constexpr Handle CurrentProcess = Kernel::Svc::PseudoHandle::CurrentProcess;
constexpr Handle UnusedHandle = 0x00018001;
constexpr int64_t NoRemoteMemory = -1;
constexpr int64_t RemoteMemorySize = 0x06000000;
constexpr uint64_t CodeSize = 0x20000;
constexpr uint64_t Untouched = 0xDEADBEEFDEADBEEF;

void Check(bool value, const char * message)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::fflush(stderr);
        std::_Exit(1);
    }
}

class StubSettings final : public IModuleSettings
{
public:
    const char * GetString(const char *) const override
    {
        return "";
    }
    bool GetBool(const char *) const override
    {
        return false;
    }
    int32_t GetInt(const char *) const override
    {
        return 0;
    }
    float GetFloat(const char *) const override
    {
        return 0.0f;
    }
    void SetString(const char *, const char *) override
    {
    }
    void SetBool(const char *, bool) override
    {
    }
    void SetInt(const char *, int32_t) override
    {
    }
    void SetFloat(const char *, float) override
    {
    }
    void SetDefaultBool(const char *, bool) override
    {
    }
    void SetDefaultInt(const char *, int) override
    {
    }
    void SetDefaultFloat(const char *, float) override
    {
    }
    void SetDefaultString(const char *, const char *) override
    {
    }
    const char * GetSectionSettings(const char *) const override
    {
        return "";
    }
    void SetSectionSettings(const char *, const char *) override
    {
    }
    void RegisterCallback(const char *, SettingChangeCallback, void *) override
    {
    }
    void UnregisterCallback(const char *, SettingChangeCallback, void *) override
    {
    }
    void SetDebugSetting(const char *, bool) override
    {
    }
    bool DebugSettingsEnabled() const override
    {
        return false;
    }
    const char * GetGameSectionSettings(const char *) const override
    {
        return "";
    }
    void SetGameSectionSettings(const char *, const char *) override
    {
    }
    const char * GetGameSectionDefaults(const char *) const override
    {
        return "";
    }
};

// No guest code runs: the processes get no cores.
class StubCpu final : public ICpu
{
public:
    bool Initialize() override
    {
        return true;
    }
    IRuntimeCodePatch * CreateRuntimeCodePatch(const uint8_t *, uint32_t, uint64_t) override
    {
        return nullptr;
    }
    IExclusiveMonitor * CreateExclusiveMonitor(IMemory &) override
    {
        return nullptr;
    }
    IPatchCollection * CreatePatchCollection(bool) override
    {
        return nullptr;
    }
    ICpuCore * CreateCpuCore(ICoreSystem &, bool, bool, IKernelProcess &, uint32_t) override
    {
        return nullptr;
    }
    void RegisterCodeModule(uint64_t, uint64_t, const uint8_t *, uint32_t) override
    {
    }
    void UnregisterCodeModule(uint64_t, uint64_t) override
    {
    }
    void SetApplication(uint64_t, const char *) override
    {
    }
    uint64_t ExportAotRecipes(uint64_t, const char *, const char *) override
    {
        return 0;
    }
    int64_t ImportAotRecipes(const char *, uint64_t) override
    {
        return 0;
    }
};

class StubController final : public IInputController
{
public:
    void GetState(InputControllerState &) const override
    {
    }
    void StatusUpdate() override
    {
    }
    uint32_t GetCameraData(uint64_t &, InputCameraFormat &, uint8_t *, uint32_t) const override
    {
        return 0;
    }
    void GetNfcStatus(InputNfcStatus &) const override
    {
    }
    bool SetVibration(InputDeviceIndex, const InputVibration &) override
    {
        return false;
    }
    bool IsVibrationEnabled(InputDeviceIndex) const override
    {
        return false;
    }
    InputDriverResult SetPollingMode(InputDeviceIndex, InputPollingMode) override
    {
        return {};
    }
    bool SetCameraFormat(InputCameraFormat) override
    {
        return false;
    }
    void SetLedPattern(bool, bool, bool, bool) override
    {
    }
    void SetGyroscopeZeroDriftMode(InputGyroscopeZeroDriftMode) override
    {
    }
    InputNfcState SupportsNfc() const override
    {
        return {};
    }
    bool StartNfcPolling() override
    {
        return false;
    }
    bool StopNfcPolling() override
    {
        return false;
    }
    bool ReadAmiiboData(uint8_t *, uint32_t, uint32_t &) override
    {
        return false;
    }
    bool WriteNfcData(const uint8_t *, uint32_t) override
    {
        return false;
    }
    bool ReadMifareData(const InputMifareRequest &, InputMifareRequest &) override
    {
        return false;
    }
    bool WriteMifareData(const InputMifareRequest &) override
    {
        return false;
    }
    void RegisterCallback(ControllerEventCallback, void *) override
    {
    }
    void UnregisterCallback(ControllerEventCallback, void *) override
    {
    }
    void GetPlayerConfig(InputPlayerConfig &) const override
    {
    }
    void SetPlayerConfig(const InputPlayerConfig &) override
    {
    }
    void ReloadFromSettings() override
    {
    }
    void SaveCurrentConfig() override
    {
    }
};

class StubInput final : public IInput
{
public:
    uint16_t Version() const override
    {
        return MODULE_INPUT_SPECS_VERSION;
    }
    void InitializeInput() override
    {
    }
    void ReloadInputDevices() override
    {
    }
    IInputController & Controller(uint32_t) override
    {
        return m_controller;
    }
    void GetConsoleState(InputConsoleState &) const override
    {
    }
    void GetKeyboardState(InputKeyboardState &) const override
    {
    }
    void GetMouseState(InputMouseState &) const override
    {
    }
    IInputHost & Host() override
    {
        std::abort();
    }
    IInputConfig & Config() override
    {
        std::abort();
    }
    IInputAndroid * Android() override
    {
        return nullptr;
    }

private:
    StubController m_controller;
};

class StubModules final : public StubSystemModulesBase
{
public:
    ICpu & Cpu() override
    {
        return m_cpu;
    }
    IInput & Input() override
    {
        return m_input;
    }

private:
    StubCpu m_cpu;
    StubInput m_input;
};

class Metadata final : public IProgramMetadata
{
public:
    explicit Metadata(int64_t remote_memory_size) :
        m_remote_memory_size(remote_memory_size)
    {
    }
    bool Is64BitProgram() const override
    {
        return true;
    }
    ProgramAddressSpaceType GetAddressSpaceType() const override
    {
        return ProgramAddressSpaceType::Is39Bit;
    }
    uint8_t GetMainThreadPriority() const override
    {
        return 44;
    }
    uint8_t GetMainThreadCore() const override
    {
        return 0;
    }
    uint32_t GetMainThreadStackSize() const override
    {
        return 0x100000;
    }
    uint64_t GetTitleID() const override
    {
        return 0x0100000000010000;
    }
    uint64_t GetFilesystemPermissions() const override
    {
        return 0;
    }
    uint32_t GetSystemResourceSize() const override
    {
        return 0x1800000;
    }
    PoolPartition GetPoolPartition() const override
    {
        return PoolPartition::Application;
    }
    const uint32_t * GetKernelCapabilities() const override
    {
        return &ThreadCapability;
    }
    uint32_t GetKernelCapabilitiesSize() const override
    {
        return 1;
    }
    const char * GetName() const override
    {
        return "test";
    }
    int64_t GetRemoteMemorySize() const
    {
        return m_remote_memory_size;
    }

private:
    static constexpr uint32_t ThreadCapability = 0x030043F7;
    int64_t m_remote_memory_size;
};

// Makes a new process with one thread the caller of the SVCs.
class Program
{
public:
    Program(Core::System & system, int64_t remote_memory_size) :
        m_system(system),
        m_process(Kernel::KProcess::Create(system.Kernel()))
    {
        Kernel::KernelCore & kernel = system.Kernel();
        const Metadata metadata(remote_memory_size);
        Check(m_process->LoadFromMetadata(metadata, CodeSize, 0, false).IsSuccess(), "the process loads");
        // KProcess::Run does this too, but also starts guest code.
        Check(m_process->GetHandleTable().Initialize(0).IsSuccess(), "the handle table starts");
        Kernel::KProcess::Register(kernel, m_process);
        kernel.AppendNewProcess(m_process);

        Kernel::KThread * thread = Kernel::KThread::Create(kernel);
        Check(Kernel::KThread::InitializeDummyThread(thread, m_process).IsSuccess(), "the thread starts");
        Kernel::KThread::Register(kernel, thread);
        kernel.SetCurrentEmuThread(thread);
    }

    Kernel::KProcess & Process()
    {
        return *m_process;
    }

    Handle OpenHandle(Kernel::KProcess & process)
    {
        Handle handle = Kernel::Svc::InvalidHandle;
        Check(m_process->GetHandleTable().Add(&handle, &process).IsSuccess(), "the handle opens");
        return handle;
    }

    Result Ask(uint32_t type, Handle handle, uint64_t sub_id, uint64_t & value)
    {
        value = Untouched;
        return Kernel::Svc::GetInfo(m_system, &value, static_cast<InfoType>(type), handle, sub_id);
    }

    void CheckAnswer(uint32_t type, Handle handle, uint64_t expected)
    {
        uint64_t value = 0;
        const Result result = Ask(type, handle, 0, value);
        if (result.IsError() || value != expected)
        {
            std::fprintf(stderr, "type %u: result 0x%X value 0x%llX, expected 0x%llX\n", type, result.raw, static_cast<unsigned long long>(value), static_cast<unsigned long long>(expected));
            Check(false, "the type is answered");
        }
    }

    void CheckError(uint32_t type, Handle handle, uint64_t sub_id, Result expected)
    {
        uint64_t value = 0;
        const Result result = Ask(type, handle, sub_id, value);
        if (result != expected || value != Untouched)
        {
            std::fprintf(stderr, "type %u handle 0x%X sub id %llu: result 0x%X, expected 0x%X\n", type, handle, static_cast<unsigned long long>(sub_id), result.raw, expected.raw);
            Check(false, "the type is refused");
        }
    }

private:
    Core::System & m_system;
    Kernel::KProcess * m_process;
};

void CheckOtherTypes(Program & program)
{
    Kernel::KProcessPageTable & page_table = program.Process().GetKPageTable();
    program.CheckAnswer(2, CurrentProcess, page_table.GetAliasRegionStart().GetValue());
    program.CheckAnswer(3, CurrentProcess, page_table.GetAliasRegionSize());
    program.CheckAnswer(23, CurrentProcess, 1);
    program.CheckAnswer(28, CurrentProcess, 0);
    program.CheckAnswer(36, CurrentProcess, page_table.GetAddressSpaceSize());
    program.CheckAnswer(37, CurrentProcess, 0);
    program.CheckError(28, CurrentProcess, 1, Kernel::ResultInvalidEnumValue);
    program.CheckError(28, UnusedHandle, 0, Kernel::ResultInvalidHandle);
    program.CheckError(34, CurrentProcess, 0, Kernel::ResultInvalidEnumValue);
    program.CheckError(35, CurrentProcess, 0, Kernel::ResultInvalidEnumValue);
}

void CheckWithoutRemoteMemory(Core::System & system)
{
    Program program(system, NoRemoteMemory);
    for (uint32_t type = 29; type <= 33; type++)
    {
        program.CheckError(type, CurrentProcess, 0, Kernel::ResultInvalidEnumValue);
        program.CheckError(type, CurrentProcess, 1, Kernel::ResultInvalidEnumValue);
        program.CheckError(type, UnusedHandle, 0, Kernel::ResultInvalidEnumValue);
        program.CheckError(type, Kernel::Svc::InvalidHandle, 0, Kernel::ResultInvalidEnumValue);
    }
    CheckOtherTypes(program);
}

// The calls nnSdk makes with the answers: the allocator of virtual memory maps its first chunk at the
// start of the alias region, and the loader protects the relocated data of a module.
void CheckFollowingCalls(Core::System & system, Program & program)
{
    uint64_t alignment = 0;
    Check(program.Ask(33, CurrentProcess, 0, alignment).IsSuccess(), "the alignment is answered");
    Kernel::KProcessPageTable & page_table = program.Process().GetKPageTable();

    const uint64_t alias = page_table.GetAliasRegionStart().GetValue();
    Check(Kernel::Svc::MapPhysicalMemory(system, alias, alignment).IsSuccess(), "physical memory of that size maps");
    Check(Kernel::Svc::MapPhysicalMemory(system, alias + alignment, alignment).IsSuccess(), "physical memory maps after it");
    Check(Kernel::Svc::UnmapPhysicalMemory(system, alias, alignment * 2).IsSuccess(), "physical memory unmaps");

    const uint64_t relro = program.Process().GetEntryPoint().GetValue();
    Check(page_table.SetProcessMemoryPermission(relro, CodeSize, Kernel::Svc::MemoryPermission::ReadWrite).IsSuccess(), "the module has data");
    Check(Kernel::Svc::SetMemoryPermission(system, relro, alignment, Kernel::Svc::MemoryPermission::Read).IsSuccess(), "data of that size is made read only");
    constexpr uint32_t PermissionLocked = static_cast<uint32_t>(Kernel::Svc::MemoryAttribute::PermissionLocked);
    Check(Kernel::Svc::SetMemoryAttribute(system, relro, alignment, PermissionLocked, PermissionLocked).IsSuccess(), "its permission is locked");
}

void CheckWithRemoteMemory(Core::System & system, int64_t size)
{
    Program program(system, size);
    const Handle handles[] = {CurrentProcess, program.OpenHandle(program.Process())};
    for (const Handle handle : handles)
    {
        program.CheckAnswer(29, handle, 0);
        program.CheckAnswer(30, handle, 0);
        program.CheckAnswer(31, handle, static_cast<uint64_t>(size));
        program.CheckAnswer(32, handle, 0);
        program.CheckAnswer(33, handle, 0x1000);
    }
    for (uint32_t type = 29; type <= 33; type++)
    {
        program.CheckError(type, CurrentProcess, 1, Kernel::ResultInvalidEnumValue);
        program.CheckError(type, UnusedHandle, 0, Kernel::ResultInvalidHandle);
        program.CheckError(type, Kernel::Svc::InvalidHandle, 0, Kernel::ResultInvalidHandle);
    }
    CheckOtherTypes(program);
    CheckFollowingCalls(system, program);
}
} // namespace

int main()
{
    StubSettings settings;
    g_settings = &settings;
    StubModules modules;
    Core::System system(modules);
    system.Initialize();
    system.Kernel().Initialize();

    CheckWithoutRemoteMemory(system);
    CheckWithRemoteMemory(system, RemoteMemorySize);
    CheckWithRemoteMemory(system, 0);

    std::puts("PASS: types 29 to 33 answered for a process with a remote memory size, refused without one");
    std::fflush(stdout);
    // The kernel has no guest threads to stop, which its shutdown waits for.
    std::_Exit(0);
}
