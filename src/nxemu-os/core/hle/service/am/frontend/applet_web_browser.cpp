// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/service/am/frontend/applet_web_browser.h"
#include "applets/web_browser.h"
#include "core/core.h"
#include "core/file_sys/fs_filesystem.h"
#include "core/hle/result.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "yuzu_common/fs/file.h"
#include "yuzu_common/fs/fs.h"
#include "yuzu_common/fs/path_util.h"
#include "yuzu_common/logging/log.h"
#include "yuzu_common/string_util.h"
#include "yuzu_common/assert_format.h"

namespace Service::AM::Frontend
{

namespace
{

template <typename T>
void ParseRawValue(T & value, const std::vector<uint8_t> & data)
{
    static_assert(std::is_trivially_copyable_v<T>, "It's undefined behavior to use memcpy with non-trivially copyable objects");
    std::memcpy(&value, data.data(), data.size());
}

template <typename T>
T ParseRawValue(const std::vector<uint8_t> & data)
{
    T value;
    ParseRawValue(value, data);
    return value;
}

std::string ParseStringValue(const std::vector<uint8_t> & data)
{
    return Common::StringFromFixedZeroTerminatedBuffer((const char *)data.data(),data.size());
}

std::string GetMainURL(const std::string & url)
{
    const auto index = url.find('?');

    if (index == std::string::npos)
    {
        return url;
    }

    return url.substr(0, index);
}

// Nintendo CDN addresses name their environment with a '%' in the host: it becomes lp1, the retail one. A '%'
// anywhere else is the address's own percent-encoding.
std::string ResolveURL(const std::string & url)
{
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos)
    {
        return url;
    }
    const size_t host_begin = scheme + 3;
    const size_t host_end = url.find_first_of("/?#", host_begin);
    const size_t index = url.find('%', host_begin);
    if (index == std::string::npos || (host_end != std::string::npos && index >= host_end))
    {
        return url;
    }

    return url.substr(0, index) + "lp1" + url.substr(index + 1);
}

WebArgInputTLVMap ReadWebArgs(const std::vector<uint8_t> & web_arg, WebArgHeader & web_arg_header)
{
    std::memcpy(&web_arg_header, web_arg.data(), sizeof(WebArgHeader));

    if (web_arg.size() == sizeof(WebArgHeader))
    {
        return {};
    }

    WebArgInputTLVMap input_tlv_map;

    uint64_t current_offset = sizeof(WebArgHeader);

    for (std::size_t i = 0; i < web_arg_header.total_tlv_entries; ++i)
    {
        if (web_arg.size() < current_offset + sizeof(WebArgInputTLV))
        {
            return input_tlv_map;
        }

        WebArgInputTLV input_tlv;
        std::memcpy(&input_tlv, web_arg.data() + current_offset, sizeof(WebArgInputTLV));

        current_offset += sizeof(WebArgInputTLV);

        if (web_arg.size() < current_offset + input_tlv.arg_data_size)
        {
            return input_tlv_map;
        }

        std::vector<uint8_t> data(input_tlv.arg_data_size);
        std::memcpy(data.data(), web_arg.data() + current_offset, input_tlv.arg_data_size);

        current_offset += input_tlv.arg_data_size;

        input_tlv_map.insert_or_assign(input_tlv.input_tlv_type, std::move(data));
    }

    return input_tlv_map;
}

IVirtualFilePtr GetOfflineRomFS(Core::System & system, uint64_t title_id, LoaderContentRecordType nca_type)
{
    ISystemloader & loader = system.GetSystemloader();

    if (nca_type == LoaderContentRecordType::Data)
    {
        IFileSystemController & fsc = loader.FileSystemController();
        IFileSysRegisteredCache & nand = fsc.GetSystemNANDContents();
        const FileSysNCAPtr nca(nand.GetEntry(title_id, nca_type));
        if (nca)
        {
            IVirtualFilePtr romfs(nca->GetRomFS());
            if (romfs)
            {
                return romfs;
            }
        }

        LOG_ERROR(Service_AM, "Data NCA for title_id={:016X} not in System NAND; using synthesized system archive", title_id);
        return IVirtualFilePtr(loader.SynthesizeSystemArchive(title_id));
    }

    const FileSysNCAPtr nca(loader.GetContentProviderEntry(title_id, nca_type));
    IVirtualFilePtr romfs;
    if (nca)
    {
        romfs = IVirtualFilePtr(nca->GetRomFS());
    }
    if (romfs)
    {
        return romfs;
    }

    if (nca_type == LoaderContentRecordType::HtmlDocument)
    {
        LOG_WARNING(Service_AM, "Falling back to manual RomFS from the loaded application.");
        IRomInfoPtr loaded(loader.LoadedRomInfo());
        if (loaded)
        {
            romfs = IVirtualFilePtr(loaded->ReadManualRomFS());
        }
    }

    if (!romfs)
    {
        LOG_ERROR(Service_AM, "NCA of type={} with title_id={:016X} is not found in the ContentProvider!", nca_type, title_id);
    }
    return romfs;
}

bool CopyVirtualDirectoryTree(IVirtualDirectoryPtr & src, IVirtualDirectoryPtr & dst)
{
    if (!src || !dst)
    {
        return false;
    }

    IVirtualFileListPtr files(src->GetFiles());
    if (files)
    {
        const uint32_t file_count = files->GetSize();
        for (uint32_t i = 0; i < file_count; ++i)
        {
            IVirtualFilePtr src_file(files->GetItem(i));
            if (!src_file)
            {
                continue;
            }
            IVirtualFilePtr dst_file(dst->CreateFile(src_file->GetName()));
            if (!dst_file)
            {
                return false;
            }
            const uint64_t sz = src_file->GetSize();
            if (!dst_file->Resize(sz))
            {
                return false;
            }
            constexpr uint64_t k_chunk = 0x100000;
            std::vector<uint8_t> buf(static_cast<std::size_t>(std::min<uint64_t>(k_chunk, std::max<uint64_t>(sz, 1ULL))));
            uint64_t off = 0;
            while (off < sz)
            {
                const uint64_t chunk = std::min<uint64_t>(static_cast<uint64_t>(buf.size()), sz - off);
                if (src_file->ReadBytes(buf.data(), chunk, off) != chunk)
                {
                    return false;
                }
                if (dst_file->WriteBytes(buf.data(), chunk, off) != chunk)
                {
                    return false;
                }
                off += chunk;
            }
        }
    }

    IVirtualDirectoryListPtr subs(src->GetSubdirectories());
    if (!subs)
    {
        return true;
    }

    const uint32_t dir_count = subs->GetSize();
    for (uint32_t i = 0; i < dir_count; ++i)
    {
        IVirtualDirectoryPtr sub_src(subs->GetItem(i));
        if (!sub_src)
        {
            continue;
        }
        IVirtualDirectoryPtr sub_dst(dst->CreateSubdirectory(sub_src->GetName()));
        if (!sub_dst)
        {
            return false;
        }
        if (!CopyVirtualDirectoryTree(sub_src, sub_dst))
        {
            return false;
        }
    }
    return true;
}

} // namespace

WebBrowser::WebBrowser(Core::System & system_, std::shared_ptr<Applet> applet_, LibraryAppletMode applet_mode_, IWebBrowserApplet & frontend_) :
    FrontendApplet{system_, applet_, applet_mode_},
    frontend(frontend_)
{
}

WebBrowser::~WebBrowser() = default;

void WebBrowser::Initialize()
{
    FrontendApplet::Initialize();

    LOG_INFO(Service_AM, "Initializing Web Browser Applet.");
    LOG_DEBUG(Service_AM, "Initializing Applet with common_args: arg_version={}, lib_version={}, play_startup_sound={}, size={}, system_tick={}, theme_color={}", common_args.arguments_version, common_args.library_version, common_args.play_startup_sound, common_args.size, common_args.system_tick, common_args.theme_color);

    web_applet_version = WebAppletVersion{common_args.library_version};

    const auto web_arg_storage = PopInData();
    ASSERT(web_arg_storage != nullptr);

    const auto & web_arg = web_arg_storage->GetData();
    ASSERT_OR_EXECUTE(web_arg.size() >= sizeof(WebArgHeader), { return; });

    web_arg_input_tlv_map = ReadWebArgs(web_arg, web_arg_header);

    LOG_DEBUG(Service_AM, "WebArgHeader: total_tlv_entries={}, shim_kind={}", web_arg_header.total_tlv_entries, web_arg_header.shim_kind);

    switch (web_arg_header.shim_kind)
    {
    case ShimKind::Shop:
        InitializeShop();
        break;
    case ShimKind::Login:
        InitializeLogin();
        break;
    case ShimKind::Offline:
        InitializeOffline();
        break;
    case ShimKind::Share:
        InitializeShare();
        break;
    case ShimKind::Web:
        InitializeWeb();
        break;
    case ShimKind::Wifi:
        InitializeWifi();
        break;
    case ShimKind::Lobby:
        InitializeLobby();
        break;
    default:
        ASSERT_MSG(false, "Invalid ShimKind={}", web_arg_header.shim_kind);
        break;
    }
}

Result WebBrowser::GetStatus() const
{
    return status;
}

void WebBrowser::ExecuteInteractive()
{
    UNIMPLEMENTED_MSG("WebSession is not implemented");
}

void WebBrowser::Execute()
{
    switch (web_arg_header.shim_kind)
    {
    case ShimKind::Shop:
        ExecuteShop();
        break;
    case ShimKind::Login:
        ExecuteLogin();
        break;
    case ShimKind::Offline:
        ExecuteOffline();
        break;
    case ShimKind::Share:
        ExecuteShare();
        break;
    case ShimKind::Web:
        ExecuteWeb();
        break;
    case ShimKind::Wifi:
        ExecuteWifi();
        break;
    case ShimKind::Lobby:
        ExecuteLobby();
        break;
    default:
        ASSERT_MSG(false, "Invalid ShimKind={}", web_arg_header.shim_kind);
        WebBrowserExit(WebExitReason::EndButtonPressed);
        break;
    }
}

void WebBrowser::ExtractOfflineRomFS()
{
    LOG_DEBUG(Service_AM, "Extracting RomFS to {}", Common::FS::PathToUTF8String(offline_cache_dir));

    if (!offline_romfs)
    {
        LOG_ERROR(Service_AM, "ExtractOfflineRomFS: no offline RomFS file");
        return;
    }

    IVirtualDirectoryPtr extracted_romfs(offline_romfs->ExtractRomFS());
    if (!extracted_romfs)
    {
        LOG_ERROR(Service_AM, "ExtractOfflineRomFS: RomFS extract failed");
        return;
    }

    ISystemloader & loader = system.GetSystemloader();
    const std::string cache_path_utf8 = Common::FS::PathToUTF8String(offline_cache_dir);
    IVirtualDirectoryPtr temp_dir(loader.Filesystem().CreateDirectory(cache_path_utf8.c_str(), VirtualFileOpenMode::ReadWrite));
    if (!temp_dir)
    {
        LOG_ERROR(Service_AM, "ExtractOfflineRomFS: could not create cache directory {}", cache_path_utf8);
        return;
    }

    if (!CopyVirtualDirectoryTree(extracted_romfs, temp_dir))
    {
        LOG_ERROR(Service_AM, "ExtractOfflineRomFS: failed to copy RomFS into {}", cache_path_utf8);
    }
}

std::vector<uint8_t> MakeWebExitData(ShimKind shim_kind, WebAppletVersion version, WebExitReason exit_reason, const std::string & last_url)
{
    const bool use_tlv_output =
        (shim_kind == ShimKind::Share && version >= WebAppletVersion::Version196608) ||
        (shim_kind == ShimKind::Web && version >= WebAppletVersion::Version524288);

    if (use_tlv_output)
    {
        // Share on 3.0.0+ and Web on 8.0.0+ return a 0x2000-byte TLV storage.
        // TLVs follow the header without alignment padding.
        constexpr std::size_t tlv_storage_size = 0x2000;
        std::vector<uint8_t> out_data(tlv_storage_size, 0);
        std::size_t current_offset = sizeof(WebArgHeader);
        uint16_t tlv_count = 0;

        const auto append_tlv = [&](WebArgOutputTLVType type, const void * data,
                                    std::size_t data_size) -> bool
        {
            if (data_size > 0xFFFF ||
                current_offset + sizeof(WebArgOutputTLV) + data_size > out_data.size())
            {
                return false;
            }

            WebArgOutputTLV tlv{};
            tlv.output_tlv_type = type;
            tlv.arg_data_size = static_cast<uint16_t>(data_size);
            std::memcpy(out_data.data() + current_offset, &tlv, sizeof(tlv));
            current_offset += sizeof(tlv);

            if (data_size != 0)
            {
                std::memcpy(out_data.data() + current_offset, data, data_size);
                current_offset += data_size;
            }

            ++tlv_count;
            return true;
        };

        const uint32_t exit_reason_value = static_cast<uint32_t>(exit_reason);
        const bool exit_reason_written =
            append_tlv(WebArgOutputTLVType::ShareExitReason, &exit_reason_value,
                       sizeof(exit_reason_value));
        ASSERT(exit_reason_written);

        if (!last_url.empty())
        {
            constexpr std::size_t max_last_url_size = 0x1000;
            const std::size_t copied_url_size =
                (std::min)(last_url.size(), max_last_url_size - 1);
            std::vector<char> last_url_data(copied_url_size + 1, '\0');
            std::memcpy(last_url_data.data(), last_url.data(), copied_url_size);

            const bool last_url_written =
                append_tlv(WebArgOutputTLVType::LastURL, last_url_data.data(),
                           last_url_data.size());
            const uint64_t last_url_size = static_cast<uint64_t>(last_url_data.size());
            const bool last_url_size_written =
                append_tlv(WebArgOutputTLVType::LastURLSize, &last_url_size,
                           sizeof(last_url_size));
            ASSERT(last_url_written && last_url_size_written);
        }

        WebArgHeader out_header{};
        out_header.total_tlv_entries = tlv_count;
        out_header.shim_kind = shim_kind;
        std::memcpy(out_data.data(), &out_header, sizeof(out_header));

        LOG_DEBUG(Service_AM,
                  "Web TLV return: exit_reason={}, last_url={}, tlv_count={}",
                  exit_reason, last_url, tlv_count);
        return out_data;
    }

    WebCommonReturnValue web_common_return_value{};

    web_common_return_value.exit_reason = exit_reason;
    const std::size_t copied_url_size =
        (std::min)(last_url.size(), web_common_return_value.last_url.size() - 1);
    std::memcpy(web_common_return_value.last_url.data(), last_url.data(), copied_url_size);
    web_common_return_value.last_url_size = copied_url_size + 1;

    LOG_DEBUG(Service_AM, "WebCommonReturnValue: exit_reason={}, last_url={}, last_url_size={}",
              exit_reason, last_url, web_common_return_value.last_url_size);

    std::vector<uint8_t> out_data(sizeof(WebCommonReturnValue));
    std::memcpy(out_data.data(), &web_common_return_value, out_data.size());
    return out_data;
}

std::optional<std::vector<uint8_t>> MakeWebExitDataFromArgs(const std::vector<uint8_t> & common_arg, const std::vector<uint8_t> & web_arg, WebExitReason exit_reason)
{
    if (common_arg.size() < sizeof(CommonArguments) || web_arg.size() < sizeof(WebArgHeader))
    {
        return std::nullopt;
    }

    CommonArguments common_args{};
    std::memcpy(&common_args, common_arg.data(), sizeof(CommonArguments));
    WebArgHeader header{};
    std::memcpy(&header, web_arg.data(), sizeof(WebArgHeader));

    return MakeWebExitData(header.shim_kind, WebAppletVersion{common_args.library_version}, exit_reason, {});
}

void WebBrowser::WebBrowserExit(WebExitReason exit_reason, std::string last_url)
{
    complete = true;
    PushOutData(std::make_shared<IStorage>(system, MakeWebExitData(web_arg_header.shim_kind, web_applet_version, exit_reason, last_url)));
    Exit();
}

Result WebBrowser::RequestExit()
{
    frontend.Close();
    R_SUCCEED();
}

bool WebBrowser::InputTLVExistsInMap(WebArgInputTLVType input_tlv_type) const
{
    return web_arg_input_tlv_map.find(input_tlv_type) != web_arg_input_tlv_map.end();
}

void WebBrowser::ExtractRom(void * this_)
{
    if (this_ != nullptr)
    {
        ((WebBrowser *)this_)->ExtractOfflineRomFS();
    }
}

void WebBrowser::OpenWebPage(void * this_, uint32_t exit_reason_raw, const char * last_url_utf8)
{
    if (this_ != nullptr)
    {
        ((WebBrowser *)this_)->WebBrowserExit((WebExitReason)exit_reason_raw, last_url_utf8 != nullptr ? std::string(last_url_utf8) : std::string{});
    }
}

std::optional<std::vector<uint8_t>> WebBrowser::GetInputTLVData(WebArgInputTLVType input_tlv_type)
{
    const auto map_it = web_arg_input_tlv_map.find(input_tlv_type);

    if (map_it == web_arg_input_tlv_map.end())
    {
        return std::nullopt;
    }

    return map_it->second;
}

void WebBrowser::InitializeShop()
{
}

void WebBrowser::InitializeLogin()
{
}

void WebBrowser::InitializeOffline()
{
    const auto document_path = ParseStringValue(GetInputTLVData(WebArgInputTLVType::DocumentPath).value());
    const auto document_kind = ParseRawValue<DocumentKind>(GetInputTLVData(WebArgInputTLVType::DocumentKind).value());

    std::string additional_paths;

    switch (document_kind)
    {
    case DocumentKind::OfflineHtmlPage:
    default:
        title_id = system.GetApplicationProcessProgramID();
        nca_type = LoaderContentRecordType::HtmlDocument;
        additional_paths = "html-document";
        break;
    case DocumentKind::ApplicationLegalInformation:
        title_id = ParseRawValue<uint64_t>(GetInputTLVData(WebArgInputTLVType::ApplicationID).value());
        nca_type = LoaderContentRecordType::LegalInformation;
        break;
    case DocumentKind::SystemDataPage:
        title_id = ParseRawValue<uint64_t>(GetInputTLVData(WebArgInputTLVType::SystemDataID).value());
        nca_type = LoaderContentRecordType::Data;
        break;
    }

    static constexpr std::array<const char *, 3> RESOURCE_TYPES{
        "manual",
        "legal_information",
        "system_data",
    };

    offline_cache_dir = Common::FS::GetYuzuPath(Common::FS::YuzuPath::CacheDir) / fmt::format("offline_web_applet_{}/{:016X}", RESOURCE_TYPES[static_cast<uint32_t>(document_kind) - 1], title_id);
    offline_document = Common::FS::ConcatPathSafe(offline_cache_dir, fmt::format("{}/{}", additional_paths, document_path));
}

void WebBrowser::InitializeShare()
{
}

void WebBrowser::InitializeWeb()
{
    external_url = ParseStringValue(GetInputTLVData(WebArgInputTLVType::InitialURL).value());

    // Resolve Nintendo CDN URLs.
    external_url = ResolveURL(external_url);
}

void WebBrowser::InitializeWifi()
{
}

void WebBrowser::InitializeLobby()
{
}

void WebBrowser::ExecuteShop()
{
    LOG_WARNING(Service_AM, "(STUBBED) called, Shop Applet is not implemented");
    WebBrowserExit(WebExitReason::EndButtonPressed);
}

void WebBrowser::ExecuteLogin()
{
    LOG_WARNING(Service_AM, "(STUBBED) called, Login Applet is not implemented");
    WebBrowserExit(WebExitReason::EndButtonPressed);
}

void WebBrowser::ExecuteOffline()
{
    // TODO (Morph): This is a hack for WebSession foreground web applets such as those used by
    //               Super Mario 3D All-Stars.
    // TODO (Morph): Implement WebSession.
    if (applet_mode == LibraryAppletMode::AllForegroundInitiallyHidden) 
    {
        // Complete this unsupported mode so the caller does not remain suspended.
        LOG_WARNING(Service_AM,
                    "WebSession is not implemented; completing OfflineWeb applet gracefully");
        WebBrowserExit(WebExitReason::EndButtonPressed);
        return;
    }

    const auto main_url = GetMainURL(Common::FS::PathToUTF8String(offline_document));
    const bool needs_extraction = !Common::FS::Exists(main_url);

    if (needs_extraction)
    {
        offline_romfs = GetOfflineRomFS(system, title_id, nca_type);

        if (!offline_romfs)
        {
            LOG_ERROR(Service_AM, "RomFS with title_id={:016X} and nca_type={:02X} cannot be extracted!", title_id, static_cast<unsigned>(nca_type));
            WebBrowserExit(WebExitReason::WindowClosed);
            return;
        }
    }

    LOG_INFO(Service_AM, "Opening offline document at {}", Common::FS::PathToUTF8String(offline_document));

    const std::string local_path_utf8 = Common::FS::PathToUTF8String(offline_document);
    frontend.OpenLocalWebPage(local_path_utf8.c_str(), this,
                              needs_extraction ? ExtractRom : nullptr, this, OpenWebPage);
}

void WebBrowser::ExecuteShare()
{
    LOG_WARNING(Service_AM, "(STUBBED) called, Share Applet is not implemented");
    WebBrowserExit(WebExitReason::EndButtonPressed);
}

void WebBrowser::ExecuteWeb()
{
    LOG_INFO(Service_AM, "Opening external URL at {}", external_url);

    // Ensure the applet completes even if the host browser cannot open the URL.
    frontend.OpenExternalWebPage(external_url.c_str(), this, OpenWebPage);
}

void WebBrowser::ExecuteWifi()
{
    LOG_WARNING(Service_AM, "(STUBBED) called, Wifi Applet is not implemented");
    WebBrowserExit(WebExitReason::EndButtonPressed);
}

void WebBrowser::ExecuteLobby()
{
    LOG_WARNING(Service_AM, "(STUBBED) called, Lobby Applet is not implemented");
    WebBrowserExit(WebExitReason::EndButtonPressed);
}

} // namespace Service::AM::Frontend