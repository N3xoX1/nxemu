#pragma once
#include <array>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <nxemu-module-spec/cpu.h>
#include "dynarmic/interface/exclusive_monitor.h"

#if defined(_M_X64) || defined(__x86_64__)
namespace NxCpu::Aot {
class AotBackgroundTier;
}
#endif

class CpuInterface :
    public ICpu
{
public:
    CpuInterface(ISystemModules & modules, uint32_t processorCount);
    ~CpuInterface();

    //ICpu
    bool Initialize() override;
    IRuntimeCodePatch* CreateRuntimeCodePatch(const uint8_t* text, uint32_t size, uint64_t atomic_table) override;
    IExclusiveMonitor * CreateExclusiveMonitor(IMemory & memory) override;
    IPatchCollection * CreatePatchCollection(bool is_application) override;
    ICpuCore * CreateCpuCore(ICoreSystem & system, bool is64Bit, bool usesWallClock, IKernelProcess & process, uint32_t coreIndex) override;
    void RegisterCodeModule(uint64_t code_base, uint64_t code_size, const uint8_t * code_bytes, uint32_t code_bytes_size) override;
    void UnregisterCodeModule(uint64_t code_base, uint64_t code_size) override;
    void SetApplication(uint64_t title_id, const char * display_version) override;
    uint64_t ExportAotRecipes(uint64_t title_id, const char * display_version, const char * pack_path) override;
    int64_t ImportAotRecipes(const char * pack_path, uint64_t title_id) override;

private:
#if defined(_M_X64) || defined(__x86_64__)
    struct PendingAotModule {
        uint64_t code_base = 0;
        uint64_t code_size = 0;
        std::array<uint8_t, 32> build_id{};
        uint64_t nso_hash = 0;
        std::shared_ptr<const std::vector<uint64_t>> targets;
    };
#endif
    CpuInterface() = delete;
    CpuInterface(const CpuInterface &) = delete;
    CpuInterface & operator=(const CpuInterface &) = delete;

    ISystemModules & m_modules;
    Dynarmic::ExclusiveMonitor m_monitor;
#if defined(_M_X64) || defined(__x86_64__)
    std::mutex m_aot_mutex;
    std::shared_ptr<NxCpu::Aot::AotBackgroundTier> m_aot_tier;
    std::vector<PendingAotModule> m_pending_aot_modules;
    uint64_t m_title_id = 0;
    std::string m_title_version;
#endif
};
