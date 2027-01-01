// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <vector>
#include <common/sha256.h>

#include "common/scope_exit.h"
#include <array>
#include <cstdint>
#include "core/hle/kernel/k_process.h"
#include "module_common/log.h"

#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/ro/ro.h"
#include "core/hle/service/ro/nce_runtime_module.h"
#include "core/core.h"
#include "core/hle/service/ro/ro_nro_utils.h"
#include "core/hle/service/ro/ro_results.h"
#include "core/hle/service/ro/ro_types.h"
#include "core/hle/service/server_manager.h"
#include "core/save_state/archive.h"
#include "core/save_state/object_graph.h"

namespace Service::RO {

namespace {

// Convenience definitions.
constexpr size_t MaxSessions = 0x3;
constexpr size_t MaxNrrInfos = 0x100;
constexpr size_t MaxNroInfos = 0x100;

constexpr uint64_t InvalidProcessId = 0xffffffffffffffffULL;
constexpr uint64_t InvalidContextId = 0xffffffffffffffffULL;

// Types.
using Sha256Hash = std::array<uint8_t, 32>;

struct NroInfo {
    uint64_t base_address;
    uint64_t nro_heap_address;
    uint64_t nro_heap_size;
    uint64_t bss_heap_address;
    uint64_t bss_heap_size;
    uint64_t code_size;
    uint64_t rw_size;
    uint64_t aot_code_size = 0; // text given to the AOT tier, 0 if none
    ModuleId module_id;
    std::unique_ptr<NceRuntimeModule> native_module;

    // A state has the code of the module as the game made it. The native code is made again when
    // the state is loaded, and also after it is saved.
    void Serialize(SaveState::Archive& ar, Core::System& system, Kernel::KProcess& process) {
        ar(base_address, nro_heap_address, nro_heap_size, bss_heap_address, bss_heap_size,
           code_size, rw_size, aot_code_size, module_id.data);
        uint64_t native_text_size = native_module ? native_module->GetTextSize() : 0;
        ar(native_text_size);
        if (native_text_size == 0) {
            return;
        }
        if (ar.IsLoading()) {
            if (R_FAILED(MakeNativeModule(system, process, native_text_size))) {
                throw Common::StateError("The native code of the game cannot be made again");
            }
        } else {
            native_module.reset();
            ar.Graph().RunAtEnd([this, &system, &process, native_text_size] {
                R_ASSERT(MakeNativeModule(system, process, native_text_size));
            });
        }
    }

private:
    Result MakeNativeModule(Core::System& system, Kernel::KProcess& process, uint64_t text_size) {
        std::unique_ptr<NceRuntimeModule> module;
        R_TRY(NceRuntimeModule::Prepare(module, system, process, base_address, text_size,
                                        nro_heap_size + bss_heap_size));
        R_UNLESS(module != nullptr, RO::ResultInternalError);
        R_TRY(module->Publish());
        native_module = std::move(module);
        R_SUCCEED();
    }
};

struct NrrInfo {
    uint64_t nrr_heap_address;
    uint64_t nrr_heap_size;

    // Verification.
    std::vector<Sha256Hash> hashes;

    void Serialize(Common::StateArchive& ar) {
        ar(nrr_heap_address, nrr_heap_size, hashes);
    }
};

struct ProcessContext {
    constexpr ProcessContext() = default;

    void Initialize(Kernel::KProcess* process, uint64_t process_id) {
        ASSERT(!m_in_use);

        m_nro_in_use = {};
        m_nrr_in_use = {};
        m_nro_infos = {};
        m_nrr_infos = {};
        m_nro_scan_limit = 0;
        m_nrr_scan_limit = 0;

        m_process = process;
        m_process_id = process_id;
        m_in_use = true;

        if (m_process) {
            m_process->Open();
        }
    }

    void Finalize() {
        ASSERT(m_in_use);

        // Runtime module cleanup needs the process mappings to still exist.
        m_nro_infos = {};
        if (m_process) {
            m_process->Close();
        }

        m_nro_in_use = {};
        m_nrr_in_use = {};
        m_nro_infos = {};
        m_nrr_infos = {};
        m_nro_scan_limit = 0;
        m_nrr_scan_limit = 0;

        m_process = nullptr;
        m_process_id = InvalidProcessId;
        m_in_use = false;
    }

    Kernel::KProcess* GetProcess() const {
        return m_process;
    }

    uint64_t GetProcessId() const {
        return m_process_id;
    }

    bool IsFree() const {
        return !m_in_use;
    }

    uint64_t GetProgramId(Kernel::KProcess* other_process) const {
        // Automatically select a handle, allowing for override.
        if (other_process) {
            return other_process->GetProgramId();
        } else if (m_process) {
            return m_process->GetProgramId();
        } else {
            return 0;
        }
    }

    Result GetNrrInfoByAddress(NrrInfo** out, uint64_t nrr_heap_address) {
        for (size_t i = 0; i < m_nrr_scan_limit; i++) {
            if (m_nrr_in_use[i] && m_nrr_infos[i].nrr_heap_address == nrr_heap_address) {
                if (out != nullptr) {
                    *out = std::addressof(m_nrr_infos[i]);
                }
                R_SUCCEED();
            }
        }
        R_THROW(RO::ResultNotRegistered);
    }

    Result GetFreeNrrInfo(NrrInfo** out) {
        for (size_t i = 0; i < MaxNrrInfos; i++) {
            if (!m_nrr_in_use[i]) {
                if (out != nullptr) {
                    *out = std::addressof(m_nrr_infos[i]);
                }
                R_SUCCEED();
            }
        }
        R_THROW(RO::ResultTooManyNrr);
    }

    Result GetNroInfoByAddress(NroInfo** out, uint64_t nro_address) {
        for (size_t i = 0; i < m_nro_scan_limit; i++) {
            if (m_nro_in_use[i] && m_nro_infos[i].base_address == nro_address) {
                if (out != nullptr) {
                    *out = std::addressof(m_nro_infos[i]);
                }
                R_SUCCEED();
            }
        }
        R_THROW(RO::ResultNotLoaded);
    }

    Result GetNroInfoByModuleId(NroInfo** out, const ModuleId* module_id) {
        for (size_t i = 0; i < m_nro_scan_limit; i++) {
            if (m_nro_in_use[i] && std::memcmp(std::addressof(m_nro_infos[i].module_id), module_id,
                                               sizeof(*module_id)) == 0) {
                if (out != nullptr) {
                    *out = std::addressof(m_nro_infos[i]);
                }
                R_SUCCEED();
            }
        }
        R_THROW(RO::ResultNotLoaded);
    }

    Result GetFreeNroInfo(NroInfo** out) {
        for (size_t i = 0; i < MaxNroInfos; i++) {
            if (!m_nro_in_use[i]) {
                if (out != nullptr) {
                    *out = std::addressof(m_nro_infos[i]);
                }
                R_SUCCEED();
            }
        }
        R_THROW(RO::ResultTooManyNro);
    }

    Result ValidateHasNroHash(uint64_t base_address, const NroHeader* nro_header) const {
        // Calculate hash.
        Sha256Hash hash;
        {
            const uint64_t size = nro_header->GetSize();

            std::vector<uint8_t> nro_data(size);
            m_process->GetCoreMemory().ReadBlock(base_address, nro_data.data(), size);

            SHA256 sha256;
            sha256.init();
            sha256.update(nro_data.data(), static_cast<unsigned int>(nro_data.size()));
            sha256.final(hash.data());
        }

        for (size_t i = 0; i < m_nrr_scan_limit; i++) {
            // Ensure we only check NRRs that are used.
            if (!m_nrr_in_use[i]) {
                continue;
            }

            // Locate the hash within the hash list.
            const auto hash_it = std::ranges::find(m_nrr_infos[i].hashes, hash);
            if (hash_it == m_nrr_infos[i].hashes.end()) {
                continue;
            }

            // The hash is valid!
            R_SUCCEED();
        }

        R_THROW(RO::ResultNotAuthorized);
    }

    Result ValidateNro(ModuleId* out_module_id, uint64_t* out_rx_size, uint64_t* out_ro_size,
                       uint64_t* out_rw_size, uint64_t base_address, uint64_t expected_nro_size,
                       uint64_t expected_bss_size) {
        // Ensure we have a process to work on.
        R_UNLESS(m_process != nullptr, RO::ResultInvalidProcess);

        // Read the NRO header.
        NroHeader header{};
        m_process->GetCoreMemory().ReadBlock(base_address, std::addressof(header), sizeof(header));

        // Validate header.
        R_UNLESS(header.IsMagicValid(), RO::ResultInvalidNro);

        // Read sizes from header.
        const uint64_t nro_size = header.GetSize();
        const uint64_t text_ofs = header.GetTextOffset();
        const uint64_t text_size = header.GetTextSize();
        const uint64_t ro_ofs = header.GetRoOffset();
        const uint64_t ro_size = header.GetRoSize();
        const uint64_t rw_ofs = header.GetRwOffset();
        const uint64_t rw_size = header.GetRwSize();
        const uint64_t bss_size = header.GetBssSize();

        // Validate sizes meet expected.
        R_UNLESS(nro_size == expected_nro_size, RO::ResultInvalidNro);
        R_UNLESS(bss_size == expected_bss_size, RO::ResultInvalidNro);

        // Validate all sizes are aligned.
        R_UNLESS(Common::IsAligned(text_size, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidNro);
        R_UNLESS(Common::IsAligned(ro_size, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidNro);
        R_UNLESS(Common::IsAligned(rw_size, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidNro);
        R_UNLESS(Common::IsAligned(bss_size, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidNro);

        // Validate sections are in order.
        R_UNLESS(text_ofs <= ro_ofs, RO::ResultInvalidNro);
        R_UNLESS(ro_ofs <= rw_ofs, RO::ResultInvalidNro);

        // Validate sections are sequential and contiguous.
        R_UNLESS(text_ofs == 0, RO::ResultInvalidNro);
        R_UNLESS(text_ofs + text_size == ro_ofs, RO::ResultInvalidNro);
        R_UNLESS(ro_ofs + ro_size == rw_ofs, RO::ResultInvalidNro);
        R_UNLESS(rw_ofs + rw_size == nro_size, RO::ResultInvalidNro);

        // Verify NRO hash.
        R_TRY(this->ValidateHasNroHash(base_address, std::addressof(header)));

        // Check if NRO has already been loaded.
        const ModuleId* module_id = header.GetModuleId();
        R_UNLESS(R_FAILED(this->GetNroInfoByModuleId(nullptr, module_id)), RO::ResultAlreadyLoaded);

        // Apply patches to NRO.
        // LocateAndApplyIpsPatchesToModule(module_id, static_cast<uint8_t*>(mapped_memory), nro_size);

        // Copy to output.
        *out_module_id = *module_id;
        *out_rx_size = text_size;
        *out_ro_size = ro_size;
        *out_rw_size = rw_size;
        R_SUCCEED();
    }

    std::span<NroInfo> NroInfos() {
        return std::span{m_nro_infos}.first(m_nro_scan_limit);
    }

    void Serialize(SaveState::Archive& ar, Core::System& system) {
        Kernel::KProcess* const process = system.ApplicationProcess();
        bool in_use = m_in_use;
        uint64_t process_id = m_process_id;
        ar(in_use, process_id);
        if (!in_use) {
            return;
        }
        if (process_id != process->GetProcessId()) {
            ar.Refuse("Another program loads code");
        }
        if (ar.IsLoading()) {
            Initialize(process, process_id);
        }
        ar(m_nro_in_use, m_nrr_in_use);
        m_nro_scan_limit = ar.Count(m_nro_scan_limit);
        m_nrr_scan_limit = ar.Count(m_nrr_scan_limit);
        if (m_nro_scan_limit > MaxNroInfos || m_nrr_scan_limit > MaxNrrInfos) {
            throw Common::StateError("The state is damaged");
        }
        for (NroInfo& info : NroInfos()) {
            info.Serialize(ar, system, *process);
        }
        for (NrrInfo& info : std::span{m_nrr_infos}.first(m_nrr_scan_limit)) {
            info.Serialize(ar);
        }
    }

    void SetNrrInfoInUse(const NrrInfo* info, bool in_use) {
        ASSERT(std::addressof(m_nrr_infos[0]) <= info &&
               info <= std::addressof(m_nrr_infos[MaxNrrInfos - 1]));
        const size_t index = info - std::addressof(m_nrr_infos[0]);
        m_nrr_in_use[index] = in_use;
        if (in_use) {
            m_nrr_scan_limit = std::max(m_nrr_scan_limit, index + 1);
        } else {
            while (m_nrr_scan_limit > 0 && !m_nrr_in_use[m_nrr_scan_limit - 1]) {
                --m_nrr_scan_limit;
            }
        }
    }

    void SetNroInfoInUse(const NroInfo* info, bool in_use) {
        ASSERT(std::addressof(m_nro_infos[0]) <= info &&
               info <= std::addressof(m_nro_infos[MaxNroInfos - 1]));
        const size_t index = info - std::addressof(m_nro_infos[0]);
        m_nro_in_use[index] = in_use;
        if (in_use) {
            m_nro_scan_limit = std::max(m_nro_scan_limit, index + 1);
        } else {
            while (m_nro_scan_limit > 0 && !m_nro_in_use[m_nro_scan_limit - 1]) {
                --m_nro_scan_limit;
            }
        }
    }

private:
    std::array<bool, MaxNroInfos> m_nro_in_use{};
    std::array<bool, MaxNrrInfos> m_nrr_in_use{};
    std::array<NroInfo, MaxNroInfos> m_nro_infos{};
    std::array<NrrInfo, MaxNrrInfos> m_nrr_infos{};
    // Upper bounds of slots currently marked in use in this process context. Keep
    // lookups/hash validation from scanning unused capacity added for plugins.
    size_t m_nro_scan_limit{};
    size_t m_nrr_scan_limit{};
    Kernel::KProcess* m_process{};
    uint64_t m_process_id{InvalidProcessId};
    bool m_in_use{};
};

Result ValidateAddressAndNonZeroSize(uint64_t address, uint64_t size) {
    R_UNLESS(Common::IsAligned(address, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidAddress);
    R_UNLESS(size != 0, RO::ResultInvalidSize);
    R_UNLESS(Common::IsAligned(size, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidSize);
    R_UNLESS(address < address + size, RO::ResultInvalidSize);
    R_SUCCEED();
}

Result ValidateAddressAndSize(uint64_t address, uint64_t size) {
    R_UNLESS(Common::IsAligned(address, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidAddress);
    R_UNLESS(Common::IsAligned(size, Core::Memory::YUZU_PAGESIZE), RO::ResultInvalidSize);
    R_UNLESS(size == 0 || address < address + size, RO::ResultInvalidSize);
    R_SUCCEED();
}

class RoContext {
public:
    explicit RoContext(Core::System& system) : system(system) {}

    Result RegisterProcess(size_t* out_context_id, Kernel::KProcess* process, uint64_t process_id) {
        // Validate process id.
        R_UNLESS(process != nullptr, RO::ResultInvalidProcess);
        R_UNLESS(process->GetProcessId() == process_id, RO::ResultInvalidProcess);

        // Check if a process context already exists.
        R_UNLESS(this->GetContextByProcessId(process_id) == nullptr, RO::ResultInvalidSession);

        // Allocate a context to manage the process handle.
        *out_context_id = this->AllocateContext(process, process_id);

        R_SUCCEED();
    }

    Result ValidateProcess(size_t context_id, uint64_t process_id) {
        const ProcessContext* ctx = this->GetContextById(context_id);
        R_UNLESS(ctx != nullptr, RO::ResultInvalidProcess);
        R_UNLESS(ctx->GetProcessId() == process_id, RO::ResultInvalidProcess);
        R_SUCCEED();
    }

    void UnregisterProcess(size_t context_id) {
        this->FreeContext(context_id);
    }

    Result RegisterModuleInfo(size_t context_id, uint64_t nrr_address, uint64_t nrr_size, NrrKind nrr_kind,
                              bool enforce_nrr_kind) {
        // Get context.
        ProcessContext* context = this->GetContextById(context_id);
        ASSERT(context != nullptr);

        // Validate address/size.
        R_TRY(ValidateAddressAndNonZeroSize(nrr_address, nrr_size));

        // Check we have space for a new NRR.
        NrrInfo* nrr_info = nullptr;
        R_TRY(context->GetFreeNrrInfo(std::addressof(nrr_info)));

        // Ensure we have a valid process to read from.
        Kernel::KProcess* process = context->GetProcess();
        R_UNLESS(process != nullptr, RO::ResultInvalidProcess);

        // Read NRR.
        R_UNLESS(process->GetCoreMemory().IsValidVirtualAddressRange(nrr_address, nrr_size),
                 RO::ResultInvalidAddress);
        NrrHeader header{};
        process->GetCoreMemory().ReadBlock(nrr_address, std::addressof(header), sizeof(header));

        // The hash list must be inside the NRR.
        const uint64_t hashes_offset = header.GetHashesOffset();
        const uint64_t hashes_size = sizeof(Sha256Hash) * uint64_t{header.GetNumHashes()};
        R_UNLESS(hashes_offset <= nrr_size && hashes_size <= nrr_size - hashes_offset,
                 RO::ResultInvalidNrr);

        // Set NRR info.
        context->SetNrrInfoInUse(nrr_info, true);
        nrr_info->nrr_heap_address = nrr_address;
        nrr_info->nrr_heap_size = nrr_size;

        // Read NRR hash list.
        nrr_info->hashes.resize(header.GetNumHashes());
        process->GetCoreMemory().ReadBlock(nrr_address + header.GetHashesOffset(),
                                       nrr_info->hashes.data(),
                                       sizeof(Sha256Hash) * header.GetNumHashes());

        R_SUCCEED();
    }

    Result UnregisterModuleInfo(size_t context_id, uint64_t nrr_address) {
        // Get context.
        ProcessContext* context = this->GetContextById(context_id);
        ASSERT(context != nullptr);

        // Validate address.
        R_UNLESS(Common::IsAligned(nrr_address, Core::Memory::YUZU_PAGESIZE),
                 RO::ResultInvalidAddress);

        // Check the NRR is loaded.
        NrrInfo* nrr_info = nullptr;
        R_TRY(context->GetNrrInfoByAddress(std::addressof(nrr_info), nrr_address));

        // Nintendo does this unconditionally, whether or not the actual unmap succeeds.
        context->SetNrrInfoInUse(nrr_info, false);
        *nrr_info = {};

        R_SUCCEED();
    }

    Result MapManualLoadModuleMemory(uint64_t* out_address, size_t context_id, uint64_t nro_address,
                                     uint64_t nro_size, uint64_t bss_address, uint64_t bss_size) {
        // NXEMU_NCE_NRO_RELOAD=N unloads and reloads each NRO N times before the game sees it.
        // Each reload checks the NRR hash again, so unloading must give back the exact image.
        static const int reloads = [] {
            const char* value = std::getenv("NXEMU_NCE_NRO_RELOAD");
            return value ? std::atoi(value) : 0;
        }();
        R_TRY(MapModule(out_address, context_id, nro_address, nro_size, bss_address, bss_size));
        if (reloads <= 0) R_SUCCEED();
        // Unload with the atomic branches written into the text, as after the first atomic fault.
        GetContextById(context_id)->GetProcess()->EnableNceAtomicHandlers();
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < reloads; ++i) {
            R_TRY(UnmapManualLoadModuleMemory(context_id, *out_address));
            R_TRY(MapModule(out_address, context_id, nro_address, nro_size, bss_address, bss_size));
        }
        const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
        LOG_INFO(Service_LDR, "NCE: NRO {:#x} ({:#x} bytes) unloaded and reloaded {} times, now at {:#x}, {:.1f} ms each",
                 nro_address, nro_size, reloads, *out_address, elapsed.count() / reloads);
        R_SUCCEED();
    }

    Result MapModule(uint64_t* out_address, size_t context_id, uint64_t nro_address,
                     uint64_t nro_size, uint64_t bss_address, uint64_t bss_size) {
        // Get context.
        ProcessContext* context = this->GetContextById(context_id);
        ASSERT(context != nullptr);

        // Validate address/size.
        R_TRY(ValidateAddressAndNonZeroSize(nro_address, nro_size));
        R_TRY(ValidateAddressAndSize(bss_address, bss_size));

        const uint64_t total_size = nro_size + bss_size;
        R_UNLESS(total_size >= nro_size, RO::ResultInvalidSize);
        R_UNLESS(total_size >= bss_size, RO::ResultInvalidSize);

        // Check we have space for a new NRO.
        NroInfo* nro_info = nullptr;
        R_TRY(context->GetFreeNroInfo(std::addressof(nro_info)));
        nro_info->nro_heap_address = nro_address;
        nro_info->nro_heap_size = nro_size;
        nro_info->bss_heap_address = bss_address;
        nro_info->bss_heap_size = bss_size;

        // Map the NRO. The address is drawn from a generator seeded by the NRO header (which holds
        // its build id), so the same NRO lands at the same address whatever the load order, and
        // its compiled AOT code (keyed by address) can be reused across sessions.
        std::mt19937_64 address_random(NroAddressSeed(*context->GetProcess(), nro_address, nro_size));
        R_TRY(MapNro(std::addressof(nro_info->base_address), context->GetProcess(), nro_address,
                     nro_size, bss_address, bss_size, address_random));
        ON_RESULT_FAILURE {
            UnmapNro(context->GetProcess(), nro_info->base_address, nro_address, nro_size,
                     bss_address, bss_size);
        };

        // Validate the NRO (parsing region extents).
        uint64_t rx_size = 0, ro_size = 0, rw_size = 0;
        R_TRY(context->ValidateNro(std::addressof(nro_info->module_id), std::addressof(rx_size),
                                   std::addressof(ro_size), std::addressof(rw_size),
                                   nro_info->base_address, nro_size, bss_size));

        std::unique_ptr<NceRuntimeModule> native_module;
        R_TRY(NceRuntimeModule::Prepare(native_module, system, *context->GetProcess(),
                                       nro_info->base_address, rx_size, nro_size + bss_size));

        // Set NRO perms only after patch preparation. On failure, native_module restores text
        // and reservations before the mapping rollback returns source heap pages to the guest.
        R_TRY(SetNroPerms(context->GetProcess(), nro_info->base_address, rx_size, ro_size,
                          rw_size + bss_size));

        if (native_module) R_TRY(native_module->Publish());
        nro_info->native_module = std::move(native_module);
        context->SetNroInfoInUse(nro_info, true);
        nro_info->code_size = rx_size + ro_size;
        nro_info->rw_size = rw_size;
        nro_info->aot_code_size = RegisterAotCode(*context->GetProcess(), nro_info->base_address, rx_size);
        *out_address = nro_info->base_address;
        R_SUCCEED();
    }

    Result UnmapManualLoadModuleMemory(size_t context_id, uint64_t nro_address) {
        // Get context.
        ProcessContext* context = this->GetContextById(context_id);
        ASSERT(context != nullptr);

        // Validate address.
        R_UNLESS(Common::IsAligned(nro_address, Core::Memory::YUZU_PAGESIZE),
                 RO::ResultInvalidAddress);

        // Check the NRO is loaded.
        NroInfo* nro_info = nullptr;
        R_TRY(context->GetNroInfoByAddress(std::addressof(nro_info), nro_address));

        // Unmap.
        NroInfo nro_backup = std::move(*nro_info);
        {
            // Nintendo does this unconditionally, whether or not the actual unmap succeeds.
            context->SetNroInfoInUse(nro_info, false);
            *nro_info = {};
        }
        if (nro_backup.aot_code_size != 0) {
            system.GetSystemModules().Cpu().UnregisterCodeModule(nro_backup.base_address,
                                                                 nro_backup.aot_code_size);
        }
        // Restore canonical text while the source heap remains locked by MapCodeMemory.
        nro_backup.native_module.reset();
        R_RETURN(UnmapNro(context->GetProcess(), nro_backup.base_address,
                          nro_backup.nro_heap_address, nro_backup.code_size + nro_backup.rw_size,
                          nro_backup.bss_heap_address, nro_backup.bss_heap_size));
    }

    void Serialize(SaveState::Archive& ar) {
        for (ProcessContext& context : process_contexts) {
            context.Serialize(ar, system);
            if (!ar.IsLoading() || context.IsFree()) {
                continue;
            }
            for (NroInfo& info : context.NroInfos()) {
                if (info.aot_code_size != 0) {
                    RegisterAotCode(*context.GetProcess(), info.base_address, info.aot_code_size);
                }
            }
        }
    }

private:
    // Gives the text of a loaded NRO to the AOT tier, as the loader does for NSOs. Returns the
    // registered size (0 when the process does not use it).
    uint64_t RegisterAotCode(Kernel::KProcess& process, uint64_t base_address, uint64_t rx_size) {
        if (!process.IsApplication() || !process.Is64Bit() || rx_size == 0 ||
            rx_size > std::numeric_limits<uint32_t>::max()) {
            return 0;
        }
        std::vector<uint8_t> text(rx_size);
        process.GetCoreMemory().ReadBlock(base_address, text.data(), text.size());
        system.GetSystemModules().Cpu().RegisterCodeModule(base_address, rx_size, text.data(),
                                                           static_cast<uint32_t>(rx_size));
        LOG_INFO(Service_LDR, "AOT: NRO text at {:#x} ({:#x} bytes) registered", base_address, rx_size);
        return rx_size;
    }

    static uint64_t NroAddressSeed(Kernel::KProcess& process, uint64_t nro_address, uint64_t nro_size) {
        std::array<uint8_t, 0x80> header{};
        process.GetCoreMemory().ReadBlock(nro_address, header.data(),
                                          std::min<uint64_t>(nro_size, header.size()));
        uint64_t seed = 0xcbf29ce484222325ULL ^ nro_size;
        for (const uint8_t byte : header) {
            seed = (seed ^ byte) * 0x100000001b3ULL;
        }
        return seed;
    }

    Core::System& system;
    std::array<ProcessContext, MaxSessions> process_contexts;

    // Context Helpers.
    ProcessContext* GetContextById(size_t context_id) {
        if (context_id == InvalidContextId) {
            return nullptr;
        }

        ASSERT(context_id < process_contexts.size());
        return std::addressof(process_contexts[context_id]);
    }

    ProcessContext* GetContextByProcessId(uint64_t process_id) {
        for (size_t i = 0; i < MaxSessions; i++) {
            if (process_contexts[i].GetProcessId() == process_id) {
                return std::addressof(process_contexts[i]);
            }
        }
        return nullptr;
    }

    size_t AllocateContext(Kernel::KProcess* process, uint64_t process_id) {
        // Find a free process context.
        for (size_t i = 0; i < MaxSessions; i++) {
            ProcessContext* context = std::addressof(process_contexts[i]);

            if (context->IsFree()) {
                context->Initialize(process, process_id);
                return i;
            }
        }

        // Failure to find a free context is actually an abort condition.
        UNREACHABLE();
    }

    void FreeContext(size_t context_id) {
        if (ProcessContext* context = GetContextById(context_id); context != nullptr) {
            for (const NroInfo& info : context->NroInfos()) {
                if (info.aot_code_size != 0) {
                    system.GetSystemModules().Cpu().UnregisterCodeModule(info.base_address,
                                                                         info.aot_code_size);
                }
            }
            context->Finalize();
        }
    }
};

class RoInterface : public ServiceFramework<RoInterface> {
public:
    explicit RoInterface(Core::System& system_, const char* name_, std::shared_ptr<RoContext> ro,
                         NrrKind nrr_kind)
        : ServiceFramework{system_, name_}, m_ro(ro), m_context_id(InvalidContextId),
          m_nrr_kind(nrr_kind) {

        // clang-format off
        static const FunctionInfo functions[] = {
            {0,  C<&RoInterface::MapManualLoadModuleMemory>, "MapManualLoadModuleMemory"},
            {1,  C<&RoInterface::UnmapManualLoadModuleMemory>, "UnmapManualLoadModuleMemory"},
            {2,  C<&RoInterface::RegisterModuleInfo>, "RegisterModuleInfo"},
            {3,  C<&RoInterface::UnregisterModuleInfo>, "UnregisterModuleInfo"},
            {4,  C<&RoInterface::RegisterProcessHandle>, "RegisterProcessHandle"},
            {10, C<&RoInterface::RegisterProcessModuleInfo>, "RegisterProcessModuleInfo"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }

    ~RoInterface() {
        m_ro->UnregisterProcess(m_context_id);
    }

    Result MapManualLoadModuleMemory(Out<uint64_t> out_load_address, ClientProcessId client_pid,
                                     uint64_t nro_address, uint64_t nro_size, uint64_t bss_address, uint64_t bss_size) {
        R_TRY(m_ro->ValidateProcess(m_context_id, *client_pid));
        R_RETURN(m_ro->MapManualLoadModuleMemory(out_load_address.Get(), m_context_id, nro_address,
                                                 nro_size, bss_address, bss_size));
    }

    Result UnmapManualLoadModuleMemory(ClientProcessId client_pid, uint64_t nro_address) {
        R_TRY(m_ro->ValidateProcess(m_context_id, *client_pid));
        R_RETURN(m_ro->UnmapManualLoadModuleMemory(m_context_id, nro_address));
    }

    Result RegisterModuleInfo(ClientProcessId client_pid, uint64_t nrr_address, uint64_t nrr_size) {
        R_TRY(m_ro->ValidateProcess(m_context_id, *client_pid));
        R_RETURN(
            m_ro->RegisterModuleInfo(m_context_id, nrr_address, nrr_size, NrrKind::User, true));
    }

    Result UnregisterModuleInfo(ClientProcessId client_pid, uint64_t nrr_address) {
        R_TRY(m_ro->ValidateProcess(m_context_id, *client_pid));
        R_RETURN(m_ro->UnregisterModuleInfo(m_context_id, nrr_address));
    }

    Result RegisterProcessHandle(ClientProcessId client_pid,
                                 InCopyHandle<Kernel::KProcess> process) {
        // Register the process.
        R_RETURN(m_ro->RegisterProcess(std::addressof(m_context_id), process.Get(), *client_pid));
    }

    Result RegisterProcessModuleInfo(ClientProcessId client_pid, uint64_t nrr_address, uint64_t nrr_size,
                                     InCopyHandle<Kernel::KProcess> process) {
        // Validate the process.
        R_TRY(m_ro->ValidateProcess(m_context_id, *client_pid));

        // Register the module.
        R_RETURN(m_ro->RegisterModuleInfo(m_context_id, nrr_address, nrr_size, m_nrr_kind,
                                          m_nrr_kind == NrrKind::JitPlugin));
    }

    void Serialize(SaveState::Archive& ar) {
        ar(m_context_id);
        ar.Shared(*m_ro);
    }

private:
    std::shared_ptr<RoContext> m_ro{};
    size_t m_context_id{};
    NrrKind m_nrr_kind{};
};

} // namespace

void LoopProcess(Core::System& system) {
    auto server_manager = std::make_unique<ServerManager>(system);

    auto ro = std::make_shared<RoContext>(system);

    const auto RoInterfaceFactoryForUser = [&, ro] {
        return std::make_shared<RoInterface>(system, "ldr:ro", ro, NrrKind::User);
    };

    const auto RoInterfaceFactoryForJitPlugin = [&, ro] {
        return std::make_shared<RoInterface>(system, "ro:1", ro, NrrKind::JitPlugin);
    };

    server_manager->RegisterNamedService("ldr:ro", std::move(RoInterfaceFactoryForUser));
    server_manager->RegisterNamedService("ro:1", std::move(RoInterfaceFactoryForJitPlugin));

    ServerManager::RunServer(std::move(server_manager));
}

} // namespace Service::RO
