// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include "core/core.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/patch_sets.h"
#include "core/hle/kernel/code_set.h"
#include "core/hle/kernel/k_thread.h"
#include "core/loader/nso.h"
#include "core/loader/zstd_call_scanner.h"
#include "core/memory.h"
#include "loader_settings.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "system_loader.h"
#include "yuzu_common/common_funcs.h"
#include "common/alignment.h"
#include "common/cityhash.h"
#include "common/hex_util.h"
#include <cstdint>
#include "core/lz4_compression.h"
#include "core/zbic_compression.h"
#include "common/swap.h"
#include <nxemu-cpu/cpu_settings_identifiers.h>
#include <nxemu-module-spec/base.h>


extern IModuleSettings * g_settings;
namespace Loader
{
namespace
{
struct MODHeader
{
    u32_le magic;
    u32_le dynamic_offset;
    u32_le bss_start_offset;
    u32_le bss_end_offset;
    u32_le eh_frame_hdr_start_offset;
    u32_le eh_frame_hdr_end_offset;
    u32_le module_offset; // Offset to runtime-generated module object. typically equal to .bss base
};
static_assert(sizeof(MODHeader) == 0x1c, "MODHeader has incorrect size.");

#if defined(__APPLE__)
constexpr uint32_t NativeCodePageSize = 0x4000;
#else
constexpr uint32_t NativeCodePageSize = 0x1000;
#endif

// Past its branch range the native code patcher puts its section before the module, out of the caves' reach
bool CavesReachPatchSection(uint32_t module_size)
{
    constexpr uint32_t NativeCodeBranchRange = 128 * 1024 * 1024;
    constexpr uint32_t MaxPatchSetBytes = FileSys::PatchSets::MaxCaveBytes + 2 * NativeCodePageSize;
    constexpr uint32_t MaxFunctionHookBytes = 2 * NativeCodePageSize;
    static_assert(FunctionHookPatcher::MaxHooks * FunctionHookPatcher::SiteBytes <= NativeCodePageSize);
    return static_cast<uint64_t>(module_size) + MaxPatchSetBytes + MaxFunctionHookBytes <= NativeCodeBranchRange;
}

constexpr uint32_t PageAlignSize(uint32_t size)
{
    return static_cast<uint32_t>((size + Core::Memory::YUZU_PAGEMASK) & ~Core::Memory::YUZU_PAGEMASK);
}

void HookNvnFunctions(ModuleHooks & hooks, const NSOHeader & header, std::span<const uint8_t> unpatched_image)
{
    if (!hooks.list_nvn_functions && !hooks.wanted->HasNameStartingWith("nvn"))
    {
        return;
    }
    const NvnFunctionScanner::Module module{
        .unrelocated_image = unpatched_image,
        .text = {header.segments[0].location, header.segments[0].size},
        .rodata = {header.segments[1].location, header.segments[1].size},
        .api_info_in_rodata = {header.api_info_extent.data_offset, header.api_info_extent.size},
        .dynstr_in_rodata = {header.dynstr_extent.data_offset, header.dynstr_extent.size},
        .dynsym_in_rodata = {header.dynsyn_extent.data_offset, header.dynsyn_extent.size},
    };
    hooks.nvn_functions = NvnFunctionScanner::Scan(module);
    for (uint32_t i = 0; i < hooks.wanted->Count(); i++)
    {
        const std::optional<uint32_t> function = hooks.nvn_functions->FindImageOffset(hooks.wanted->Name(i));
        if (function.has_value())
        {
            hooks.plan->AddFunction(i, *function, unpatched_image);
        }
    }
}

std::span<const uint8_t> SegmentOf(std::span<const uint8_t> image, const NSOSegmentHeader & segment)
{
    const bool in_image = static_cast<size_t>(segment.location) + segment.size <= image.size();
    return in_image ? image.subspan(segment.location, segment.size) : std::span<const uint8_t>{};
}

void HookZstdCalls(ModuleHooks & hooks, const NSOHeader & header, std::span<const uint8_t> unpatched_image)
{
    if (!hooks.wanted->HasNameStartingWith("ZSTD_"))
    {
        return;
    }
    const ZstdCallScanner::DynSymInfo dynsym{
        .dynstr_offset = header.dynstr_extent.data_offset,
        .dynstr_size = header.dynstr_extent.size,
        .dynsym_offset = header.dynsyn_extent.data_offset,
        .dynsym_size = header.dynsyn_extent.size,
    };
    const std::span<const uint8_t> text = SegmentOf(unpatched_image, header.segments[0]);
    const std::span<const uint8_t> rodata = SegmentOf(unpatched_image, header.segments[1]);
    for (const ZstdCallScanner::Call & call : ZstdCallScanner::Scan(text, header.segments[0].location, rodata, dynsym))
    {
        const std::optional<uint32_t> hook = hooks.wanted->Find(call.name);
        if (hook.has_value())
        {
            hooks.plan->AddCall(*hook, call.offset, call.function, unpatched_image);
        }
    }
}

void HashAddedCode(ModuleHooks * hooks, std::span<const uint8_t> image, uint32_t offset, uint32_t size)
{
    if (hooks != nullptr && size != 0)
    {
        const std::span<const uint8_t> code = image.subspan(offset, size);
        hooks->added_code_hash = Common::CityHash64WithSeeds(reinterpret_cast<const char *>(code.data()), code.size(), hooks->added_code_hash, offset);
    }
}
} // Anonymous namespace

bool NSOHeader::IsSegmentCompressed(size_t segment_num) const
{
    ASSERT_MSG(segment_num < 3, "Invalid segment {}", segment_num);
    return ((flags >> segment_num) & 1) != 0;
}


AppLoader_NSO::AppLoader_NSO(FileSys::VirtualFile file_) :
    AppLoader(std::move(file_))
{
}

LoaderFileType AppLoader_NSO::IdentifyType(const FileSys::VirtualFile & in_file)
{
    uint32_t magic = 0;
    if (in_file->ReadObject(&magic) != sizeof(magic))
    {
        return LoaderFileType::Error;
    }

    if (Common::MakeMagic('N', 'S', 'O', '0') != magic)
    {
        return LoaderFileType::Error;
    }

    return LoaderFileType::NSO;
}

std::optional<uint64_t> AppLoader_NSO::LoadModule(Systemloader & loader, ISystemModules & systemModules, const FileSys::VfsFile & nso_file, uint64_t load_base, bool should_pass_arguments, bool load_into_process, std::optional<FileSys::PatchManager> pm, IPatchCollection * patch_collection, int32_t patch_index, bool is_application, bool is_64bit, ModuleHooks * hooks)
{
    if (nso_file.GetSize() < sizeof(NSOHeader))
    {
        return std::nullopt;
    }

    NSOHeader nso_header{};
    if (sizeof(NSOHeader) != nso_file.ReadObject(&nso_header))
    {
        return std::nullopt;
    }

    if (nso_header.magic != Common::MakeMagic('N', 'S', 'O', '0'))
    {
        return std::nullopt;
    }

    if (hooks != nullptr)
    {
        hooks->added_code_hash = 0;
    }
    const size_t module_start = patch_collection && load_into_process && patch_index >= 0 ? patch_collection->GetPreTextSize(patch_index) : 0;

    // Build program image
    Kernel::CodeSet codeset;
    Kernel::PhysicalMemory program_image;
    for (std::size_t i = 0; i < nso_header.segments.size(); ++i)
    {
        const NSOSegmentHeader & segment = nso_header.segments[i];
        const bool compressed = nso_header.IsSegmentCompressed(i);
        const uint32_t stored_size = compressed ? nso_header.segments_compressed_size[i] : segment.size;
        const uint64_t file_size = nso_file.GetSize();
        // Check in wide arithmetic before allocating or calling the int-sized LZ4 API.
        const uint64_t image_end = module_start + static_cast<uint64_t>(segment.location) + segment.size;
        if (segment.offset > file_size || stored_size > file_size - segment.offset ||
            segment.size > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
            stored_size > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
            image_end > std::numeric_limits<uint32_t>::max() - Core::Memory::YUZU_PAGEMASK)
        {
            LOG_ERROR(Loader, "Invalid NSO segment {} in {} (offset={:#x}, stored={}, size={})",
                      i, nso_file.GetName(), segment.offset, stored_size, segment.size);
            return std::nullopt;
        }
        std::vector<uint8_t> data = nso_file.ReadBytes(stored_size, segment.offset);
        if (data.size() != stored_size)
        {
            LOG_ERROR(Loader, "Truncated NSO segment {} in {}", i, nso_file.GetName());
            return std::nullopt;
        }
        if (compressed)
        {
            if (nso_header.IsZBICCompressed())
            {
                std::vector<uint8_t> uncompressed_data(segment.size);
                if (!Common::Compression::DecompressDataZBIC(uncompressed_data, data))
                {
                    LOG_ERROR(Loader, "ZBIC decompression failed for segment {} in {}: expected {} bytes",
                              i, nso_file.GetName(), segment.size);
                    return std::nullopt;
                }
                data = std::move(uncompressed_data);
            }
            else
            {
                data = Common::Compression::DecompressDataLZ4(data, segment.size);
                if (data.size() != segment.size)
                {
                    LOG_ERROR(Loader, "LZ4 decompression failed for segment {} in {}: expected {} bytes",
                              i, nso_file.GetName(), segment.size);
                    return std::nullopt;
                }
            }
        }
        // Preserve earlier segments even when a later segment is empty or located below them.
        program_image.resize((std::max)(program_image.size(), static_cast<size_t>(image_end)));
        if (!data.empty())
        {
            std::memcpy(program_image.data() + module_start + segment.location, data.data(), data.size());
        }
        codeset.segments[i].addr = module_start + nso_header.segments[i].location;
        codeset.segments[i].offset = module_start + nso_header.segments[i].location;
        codeset.segments[i].size = nso_header.segments[i].size;
    }

    const uint64_t argument_size = should_pass_arguments && !loaderSettings.programArguments.empty()
                                  ? NSO_ARGUMENT_DATA_ALLOCATION_SIZE : 0;
    if (program_image.size() + argument_size + static_cast<uint64_t>(nso_header.segments[2].bss_size) >
        std::numeric_limits<uint32_t>::max() - Core::Memory::YUZU_PAGEMASK ||
        (argument_size != 0 && loaderSettings.programArguments.size() >
                                  NSO_ARGUMENT_DATA_ALLOCATION_SIZE - sizeof(NSOArgumentHeader)))
    {
        LOG_ERROR(Loader, "Invalid NSO BSS or argument size in {}", nso_file.GetName());
        return std::nullopt;
    }

    if (argument_size != 0)
    {
        const std::string & arg_data = loaderSettings.programArguments;

        codeset.DataSegment().size += NSO_ARGUMENT_DATA_ALLOCATION_SIZE;
        NSOArgumentHeader args_header{NSO_ARGUMENT_DATA_ALLOCATION_SIZE, static_cast<u32_le>(arg_data.size()), {}};
        const size_t end_offset = program_image.size();
        program_image.resize(static_cast<uint32_t>(program_image.size()) + NSO_ARGUMENT_DATA_ALLOCATION_SIZE);
        std::memcpy(program_image.data() + end_offset, &args_header, sizeof(NSOArgumentHeader));
        std::memcpy(program_image.data() + end_offset + sizeof(NSOArgumentHeader), arg_data.data(), arg_data.size());
    }

    codeset.DataSegment().size += nso_header.segments[2].bss_size;
    uint32_t image_size{PageAlignSize(static_cast<uint32_t>(program_image.size()) + nso_header.segments[2].bss_size)};

    // Patch sets (core/file_sys/patch_sets.h) take the page after .bss and the cave pages after it, as more of the
    // data segment: rtld takes every executable region for a module, and fails to start the game on caves mapped
    // read-execute. The JIT runs code from any mapped page. Both passes read the sets, so the process code region
    // the layout pass sizes holds them. With native code execution the caves start on a host page after the data
    // segment, unmapped for the guest, and the process makes them executable for the host (the cave segment).
    const bool native_code = g_settings->GetBool(NXCpuSetting::NceEnabled);
    const bool native_svc = native_code && is_application && patch_collection && patch_index >= 0 && CavesReachPatchSection(static_cast<uint32_t>(image_size - module_start));
    std::optional<FileSys::PatchSets> patch_sets;
    uint32_t patch_page = image_size;
    if (pm)
    {
        const std::string build_id_raw = Common::HexToString(nso_header.build_id);
        const uint32_t max_svc_id = static_cast<uint32_t>(g_settings->GetInt(NXCpuSetting::NceMaxSvcId));
        // The frame step (nxemu-os core/frame_step.h) writes the patch page
        const FileSys::PatchSets::Support support{.page_written = true,
                                                  .native_code = native_code,
                                                  .native_svc = native_svc,
                                                  .max_svc_id = max_svc_id,
                                                  .cave_alignment = native_code ? NativeCodePageSize : FileSys::PatchSets::PageSize};
        patch_sets.emplace(pm->CollectPatchSetFiles(), build_id_raw.substr(0, build_id_raw.find_last_not_of('0') + 1), nso_file.GetName(), support);
        if (load_into_process)
        {
            patch_sets->LogProblems();
        }
        if (patch_sets->Empty())
        {
            patch_sets.reset();
        }
        else
        {
            const FileSys::PatchSets::Layout layout = patch_sets->Reserve(static_cast<uint32_t>(patch_page - module_start));
            patch_page = static_cast<uint32_t>(module_start) + layout.page_offset;
            codeset.DataSegment().size += layout.data_growth;
            image_size += layout.image_growth;
        }
    }

    const bool can_hook = is_application && is_64bit && nso_file.GetName() != "rtld";
    if (hooks != nullptr && can_hook && !hooks->plan.has_value())
    {
        // Must run before the image is patched below.
        const std::span<const uint8_t> unpatched_image = std::span<const uint8_t>(program_image.data(), program_image.size()).subspan(module_start);
        hooks->plan.emplace();
        HookNvnFunctions(*hooks, nso_header, unpatched_image);
        // The game's own Zstd is as fast with native code execution, and is kept where a mod may have changed it.
        const bool module_has_mods = (pm && pm->HasNSOPatch(nso_header.build_id, nso_file.GetName())) || patch_sets.has_value();
        if (!native_code && !module_has_mods)
        {
            HookZstdCalls(*hooks, nso_header, unpatched_image);
        }
    }

    // With native code execution this cave follows the patch sets' caves, outside the data segment like them.
    uint32_t hook_cave = image_size;
    uint32_t hook_cave_bytes = 0;
    if (hooks != nullptr && hooks->plan.has_value() && hooks->plan->CaveBytes() != 0 && (!native_code || native_svc))
    {
        const uint32_t page_size = native_code ? NativeCodePageSize : static_cast<uint32_t>(Core::Memory::YUZU_PAGESIZE);
        hook_cave = Common::AlignUp(image_size, page_size);
        hook_cave_bytes = Common::AlignUp(hooks->plan->CaveBytes(), page_size);
        image_size = hook_cave + hook_cave_bytes;
        if (!native_code)
        {
            codeset.DataSegment().size += hook_cave_bytes;
        }
    }
#if defined(__APPLE__)
    // Native code execution maps 16 KiB host pages: start every module, and the patch section
    // after the last one, on a host page, so the end of .bss never shares one with code.
    if (g_settings->GetBool(NXCpuSetting::NceEnabled))
    {
        constexpr uint32_t HostPageMask = 0x3FFF;
        image_size = (image_size + HostPageMask) & ~HostPageMask;
    }
#endif
    const bool relocating = patch_collection && patch_index >= 0 && load_into_process;
    const bool patch_follows_image = relocating && module_start == 0;
    if (patch_follows_image)
    {
        program_image.resize(image_size);
    }

    // The padding to the host page stays unmapped for the guest, as nothing follows .bss on
    // Horizon: the SDK reads program arguments from the end of rtld when that memory is
    // read-write, and an empty padding there gives every application argc = 0.
    for (std::size_t i = 0; i < nso_header.segments.size(); ++i)
    {
        codeset.segments[i].size = PageAlignSize(codeset.segments[i].size);
    }

    // Apply patches if necessary. With native code execution the layout pass patches too: the patcher plans its
    // trampolines from that pass's code and writes them over the load pass's, which would undo a patch at any
    // instruction they share.
    const std::string name = nso_file.GetName();
    const bool patch_code = load_into_process || (native_code && patch_collection && patch_index >= 0);
    if (pm && patch_code && pm->HasNSOPatch(nso_header.build_id, name))
    {
        std::span<uint8_t> patchable_section(program_image.data() + module_start, program_image.size() - module_start);
        std::vector<uint8_t> pi_header(sizeof(NSOHeader) + patchable_section.size());
        std::memcpy(pi_header.data(), &nso_header, sizeof(NSOHeader));
        std::memcpy(pi_header.data() + sizeof(NSOHeader), patchable_section.data(), patchable_section.size());

        pi_header = pm->PatchNSO(pi_header, name);

        const size_t patched_size = std::min<size_t>(pi_header.size() - sizeof(NSOHeader), image_size - module_start);
        if (module_start + patched_size > program_image.size())
        {
            program_image.resize(module_start + patched_size);
        }
        std::copy_n(pi_header.begin() + sizeof(NSOHeader), patched_size, program_image.begin() + module_start);
    }

    // After the IPS and IPSwitch patches, so a patch set sees what they changed and leaves out a set they touched
    bool reads_patch_page = false;
    uint32_t cave_offset = 0;
    uint32_t cave_size = 0;
    if (patch_sets && patch_code)
    {
        program_image.resize((std::max)(program_image.size(), static_cast<size_t>(image_size)));
        const std::span<uint8_t> module_image(program_image.data() + module_start, image_size - module_start);
        reads_patch_page = patch_sets->Apply(module_image, static_cast<uint32_t>(patch_page - module_start), load_into_process);
        HashAddedCode(hooks, module_image, static_cast<uint32_t>(patch_page - module_start) + patch_sets->CaveOffset(), patch_sets->CaveSize());
        if (native_code && patch_sets->CaveSize() != 0)
        {
            cave_offset = patch_page + patch_sets->CaveOffset();
            cave_size = patch_sets->CaveSize();
            Kernel::CodeSet::Segment & cave_segment = codeset.CaveSegment();
            cave_segment.addr = cave_offset;
            cave_segment.size = cave_size;
        }
    }

    if (hook_cave_bytes != 0 && patch_code)
    {
        program_image.resize((std::max)(program_image.size(), static_cast<size_t>(image_size)));
        const std::span<uint8_t> module_image(program_image.data() + module_start, image_size - module_start);
        hooks->plan->Apply(module_image, static_cast<uint32_t>(hook_cave - module_start));
        HashAddedCode(hooks, module_image, static_cast<uint32_t>(hook_cave - module_start), hook_cave_bytes);
        // The cave segment tells the CPU that this is code.
        Kernel::CodeSet::Segment & cave_segment = codeset.CaveSegment();
        if (cave_segment.size == 0)
        {
            cave_segment.addr = hook_cave;
        }
        cave_segment.size += hook_cave_bytes;
        if (native_code)
        {
            cave_offset = static_cast<uint32_t>(cave_segment.addr.GetValue());
            cave_size = cave_segment.size;
        }
    }

    if (patch_collection && patch_index >= 0)
    {
        const Kernel::CodeSet::Segment & code = codeset.CodeSegment();
        if (!load_into_process)
        {
            patch_collection->PatchText(patch_index, program_image.data(), image_size, (uint32_t)code.offset, code.size, cave_offset, cave_size);
        }
        else
        {
            uint64_t patch_segment_addr = 0;
            uint32_t patch_segment_size = 0;
            const uint32_t patch_bytes = patch_collection->GetTotalPatchSize();
            const size_t data_size = program_image.size();
            if (patch_follows_image)
            {
                program_image.resize(image_size + patch_bytes);
            }
            patch_collection->Relocate(patch_index, load_base, program_image.data(), &image_size, (uint32_t)code.offset, code.size, &patch_segment_addr, &patch_segment_size);
            program_image.resize(patch_follows_image ? image_size : data_size);
            if (patch_segment_size != 0)
            {
                Kernel::CodeSet::Segment & patch_segment = codeset.PatchSegment();
                patch_segment.addr = patch_segment_addr;
                patch_segment.size = patch_segment_size;
            }
        }
    }

    // If we aren't actually loading (i.e. just computing the process code layout), we are done
    if (!load_into_process)
    {
        return load_base + image_size;
    }

    // Load codeset for current process
    IOperatingSystem & operatingSystem = systemModules.OperatingSystem();
    codeset.memory = std::move(program_image);
    if (!operatingSystem.LoadModule(codeset, load_base))
    {
        return std::nullopt;
    }
    if (reads_patch_page)
    {
        operatingSystem.SetFrameStepAddress(load_base + patch_page);
    }
    // Without native code the patch set caves stay in the data segment, and only the JIT ran
    // them: every call from AOT code left it. Their own code module lets the AOT tier compile them.
    if (patch_sets && !native_code && is_application && is_64bit && patch_sets->CaveSize() != 0)
    {
        const uint64_t cave_start = static_cast<uint64_t>(patch_page) + patch_sets->CaveOffset();
        const uint64_t cave_bytes = patch_sets->CaveSize();
        if (cave_start <= codeset.memory.size() && cave_bytes <= codeset.memory.size() - cave_start)
        {
            systemModules.Cpu().RegisterCodeModule(load_base + cave_start, cave_bytes, codeset.memory.data() + cave_start, static_cast<uint32_t>(cave_bytes));
        }
    }
    return load_base + image_size;
}

AppLoader_NSO::LoadResult AppLoader_NSO::Load(Systemloader & loader, ISystemModules & systemModules)
{
    if (is_loaded)
    {
        return {LoaderResultStatus::ErrorAlreadyLoaded, {}};
    }

    modules.clear();

    // Load module
    UNIMPLEMENTED();
    return {LoaderResultStatus::ErrorAlreadyLoaded, {}};
}

LoaderResultStatus AppLoader_NSO::ReadNSOModules(Modules & out_modules)
{
    out_modules = this->modules;
    return LoaderResultStatus::Success;
}

} // namespace Loader
