// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <type_traits>
#include <cstdint>
#include "common/swap.h"
#include "core/file_sys/patch_manager.h"
#include "core/loader/function_hook_patcher.h"
#include "core/loader/function_hooks.h"
#include "core/loader/loader.h"
#include "core/loader/nvn_function_scanner.h"
#include <nxemu-module-spec/cpu.h>

namespace Loader {

struct ModuleHooks {
    const FunctionHooks * wanted{};
    bool list_nvn_functions{};
    std::optional<NvnFunctionScanner::Result> nvn_functions;
    std::optional<FunctionHookPatcher::Plan> plan;
    uint64_t added_code_hash{}; // of the caves of the patch sets and of the hooks, 0 without any
};

struct NSOSegmentHeader {
    u32_le offset;
    u32_le location;
    u32_le size;
    union {
        u32_le alignment;
        u32_le bss_size;
    };
};
static_assert(sizeof(NSOSegmentHeader) == 0x10, "NsoSegmentHeader has incorrect size.");

struct NSOHeader {
    using SHA256Hash = std::array<uint8_t, 0x20>;

    struct RODataRelativeExtent {
        u32_le data_offset;
        u32_le size;
    };

    u32_le magic;
    u32_le version;
    uint32_t reserved;
    u32_le flags;
    std::array<NSOSegmentHeader, 3> segments; // Text, RoData, Data (in that order)
    std::array<uint8_t, 0x20> build_id;
    std::array<u32_le, 3> segments_compressed_size;
    std::array<uint8_t, 0x1C> padding;
    RODataRelativeExtent api_info_extent;
    RODataRelativeExtent dynstr_extent;
    RODataRelativeExtent dynsyn_extent;
    std::array<SHA256Hash, 3> segment_hashes;

    bool IsSegmentCompressed(size_t segment_num) const;
    bool IsZBICCompressed() const {
        return ((flags >> 7) & 1) != 0;
    }
};
static_assert(sizeof(NSOHeader) == 0x100, "NSOHeader has incorrect size.");
static_assert(std::is_trivially_copyable_v<NSOHeader>, "NSOHeader must be trivially copyable.");

constexpr uint32_t NSO_ARGUMENT_DATA_ALLOCATION_SIZE = 0x9000;

struct NSOArgumentHeader {
    u32_le allocated_size;
    u32_le actual_size;
    INSERT_PADDING_BYTES(0x18);
};
static_assert(sizeof(NSOArgumentHeader) == 0x20, "NSOArgumentHeader has incorrect size.");

/// Loads an NSO file
class AppLoader_NSO final : public AppLoader {
public:
    explicit AppLoader_NSO(FileSys::VirtualFile file_);

    /**
     * Identifies whether or not the given file is a form of NSO file.
     *
     * @param in_file The file to be identified.
     *
     * @return FileType::NSO if found, or FileType::Error if some other type of file.
     */
    static LoaderFileType IdentifyType(const FileSys::VirtualFile & in_file);

    LoaderFileType GetFileType() const override
    {
        return IdentifyType(file);
    }

    static std::optional<uint64_t> LoadModule(Systemloader & loader, ISystemModules& systemModules, const FileSys::VfsFile& nso_file, uint64_t load_base, bool should_pass_arguments, bool load_into_process, std::optional<FileSys::PatchManager> pm = {}, IPatchCollection * patch_collection = nullptr, int32_t patch_index = -1, bool is_application = false, bool is_64bit = true, ModuleHooks * hooks = nullptr);
    LoadResult Load(Systemloader & loader, ISystemModules & systemModules) override;
    LoaderResultStatus ReadNSOModules(Modules& out_modules) override;

private:
    Modules modules;
};

} // namespace Loader
