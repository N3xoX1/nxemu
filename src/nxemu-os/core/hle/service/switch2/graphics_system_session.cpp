// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <span>

#include <nxemu-module-spec/video.h>

#ifdef _WIN32
#include "core/windows/timer_resolution.h"
#endif
#include "common/thread.h"

#include "yuzu_common/logging/log.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/switch2/decoder_image_layout.h"
#include "core/hle/service/switch2/gpu_session.h"
#include "core/hle/service/switch2/graphics_system_session.h"
#include "core/hle/service/switch2/native_image_layout.h"
#include "core/hle/service/switch2/switch2_ipc.h"
#include "core/hle/service/switch2/syncpt_session.h"
#include "core/hle/service/switch2/video_decoder_session.h"
#include "core/hle/service/switch2/vi2_session.h"
#include "core/hle/service/switch2_stub_interface.h"

namespace Service::Switch2 {

namespace {

// The syncpt shared memory: a 0x1000-byte page the client writes and a 0x2000-byte page it maps read-only.
// The read-only page starts with a header naming where everything else is.
constexpr uint32_t SYNCPT_HEADER_VERSION = 1;
constexpr uint64_t SYNCPT_RO_MIN_SIZE = 0x2000;
constexpr uint32_t SYNCPT_VALUES_OFFSET = 0x40;
constexpr uint32_t SYNCPT_RO_SUMMARY_OFFSET = 0x1040;
constexpr uint32_t SYNCPT_RO_BITS_OFFSET = 0x1100;
constexpr uint32_t SYNCPT_RW_SUMMARY_OFFSET = 0x0;
constexpr uint32_t SYNCPT_RW_BITS_OFFSET = 0x100;
constexpr uint32_t SYNCPT_MAX_COUNT = (0x1000 - SYNCPT_VALUES_OFFSET) / 8;
constexpr uint32_t HOST_SYNCPOINT_COUNT = 192;
#ifndef _WIN32
constexpr std::chrono::microseconds SYNCPT_POLL_INTERVAL{500};
#endif

} // namespace

IGraphicsSystemSession::IGraphicsSystemSession(Core::System& system_)
    : ServiceFramework{system_, "nx2:gsv"}, m_context{system_, "nx2:gsv"},
      m_native_objects{std::make_shared<NativeObjects>()} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {4, &IGraphicsSystemSession::Stub, "Boot"},
        {5, &IGraphicsSystemSession::Stub, "Unknown5"},
        {11, &IGraphicsSystemSession::RegisterClientHandle, "RegisterClientHandle"},
        {101, &IGraphicsSystemSession::Stub, "Unknown101"},
        {111, &IGraphicsSystemSession::CreateNativeMemory, "CreateNativeMemory"},
        {112, &IGraphicsSystemSession::DestroyNativeMemory, "DestroyNativeMemory"},
        {114, &IGraphicsSystemSession::BindNativeMemory, "BindNativeMemory"},
        {113, &IGraphicsSystemSession::StubReplyZeroed, "Unknown113"},
        {115, &IGraphicsSystemSession::QueryGrantedFeatures, "QueryGrantedFeatures"},
        {120, &IGraphicsSystemSession::StubReplyZeroed, "Unknown120"},
        {121, &IGraphicsSystemSession::StubReplyZeroed, "Unknown121"},
        {122, &IGraphicsSystemSession::StubReplyZeroed, "Unknown122"},
        {123, &IGraphicsSystemSession::StubReplyZeroed, "Unknown123"},
        {124, &IGraphicsSystemSession::StubReplyZeroed, "Unknown124"},
        {125, &IGraphicsSystemSession::StubReplyZeroed, "Unknown125"},
        {126, &IGraphicsSystemSession::GetSessionFlag, "GetSessionFlag"},
        {201, &IGraphicsSystemSession::CheckPermission, "CheckPermission201"},
        {202, &IGraphicsSystemSession::OpenSyncptSession, "OpenSyncptSession"},
        {204, &IGraphicsSystemSession::AttachSyncptMemory, "AttachSyncptMemory"},
        {301, &IGraphicsSystemSession::CheckPermission, "CheckPermission301"},
        {305, &IGraphicsSystemSession::OpenVi2Session, "OpenVi2Session"},
        {314, &IGraphicsSystemSession::StubReplyZeroed, "DestroyNativeWindowAliasImagePool"},
        {315, &IGraphicsSystemSession::StubReplyZeroed, "CreateNativeWindowAliasImagePool"},
        {401, &IGraphicsSystemSession::CheckPermission, "CheckPermission401"},
        {402, &IGraphicsSystemSession::CheckPermission, "CheckPermission402"},
        {403, &IGraphicsSystemSession::CheckPermission, "CheckPermission403"},
        {423, &IGraphicsSystemSession::BindNativeGpuMemory, "BindNativeGpuMemory"},
        {426, &IGraphicsSystemSession::QueryNativeImage, "MapNativeImage"},
        {427, &IGraphicsSystemSession::StubReplyZeroed, "UnmapNativeImage"},
        {428, &IGraphicsSystemSession::QueryNativeImage, "QueryNativeImage"},
        {429, &IGraphicsSystemSession::CreateNativeImage, "CreateNativeImage"},
        {430, &IGraphicsSystemSession::DestroyNativeImage, "DestroyNativeImage"},
        {434, &IGraphicsSystemSession::AttachGpuAddressSpace, "AttachGpuAddressSpace"},
        {435, &IGraphicsSystemSession::CalculateNativeImageSize, "CalculateNativeImageSize"},
        {494, &IGraphicsSystemSession::CheckPermission, "CheckPermission494"},
        {497, &IGraphicsSystemSession::OpenGpuSession, "OpenGpuSession"},
        {801, &IGraphicsSystemSession::CheckPermission, "CheckPermission801"},
        {901, &IGraphicsSystemSession::Stub, "InitializeVideoDecoder"},
        {902, &IGraphicsSystemSession::OpenVideoDecoderSession, "OpenVideoDecoderSession"},
        {906, &IGraphicsSystemSession::OpenVideoDecoderSession, "OpenVideoDecoderSessionWithVersion"},
        {911, &IGraphicsSystemSession::CreateDecoderImages, "CreateDecoderImages"},
        {912, &IGraphicsSystemSession::DestroyNativeImage, "DestroyDecoderImage"},
        {961, &IGraphicsSystemSession::DescribeDecoderImage, "DescribeDecoderImage"},
        {991, &IGraphicsSystemSession::CalculateDecoderImageSize, "CalculateDecoderImageSize"},
        {1001, &IGraphicsSystemSession::Stub, "InitializeVideoDecoder2"},
        {1002, &IGraphicsSystemSession::OpenVideoDecoderSession, "OpenVideoDecoderSession2"},
        {1101, &IGraphicsSystemSession::CheckPermission, "CheckPermission1101"},
        {1102, &IGraphicsSystemSession::CheckPermission, "CheckPermission1102"},
        {1111, &IGraphicsSystemSession::SetFeatureVersion, "SetFeatureVersion"},
        {1121, &IGraphicsSystemSession::OpenGpuTimeSession, "OpenGpuTimeSession"},
        {1402, &IGraphicsSystemSession::OpenNvsrvSession, "OpenNvsrvSession"},
        {1501, &IGraphicsSystemSession::CheckPermission, "CheckPermission1501"},
        {1502, &IGraphicsSystemSession::CheckPermission, "CheckPermission1502"},
        {1503, &IGraphicsSystemSession::CheckPermission, "CheckPermission1503"},
        {1510, &IGraphicsSystemSession::CalculateRequirements, "CalculateRequirements"},
        {1601, &IGraphicsSystemSession::CheckPermission, "CheckPermission1601"},
    };
    // clang-format on
    RegisterHandlersTipc(functions);
}

IGraphicsSystemSession::~IGraphicsSystemSession() {
    m_syncpt_poll = {};
    for (Kernel::KEvent* event : m_syncpt_events) {
        if (event != nullptr) {
            m_context.CloseEvent(event);
        }
    }
}

void IGraphicsSystemSession::Stub(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    LogStubOnce(ctx, fmt::format("[2]={:#x} [3]={:#x} [4]={:#x}", words[2], words[3], words[4]));
    TipcReplyWords(ctx, {});
}

// Each permission check tests one bit the session was opened with; games only ask for features they have.
void IGraphicsSystemSession::CheckPermission(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {});
}

// 115(uint64_t requested feature flags): the granted subset, which is all of them. Zero would deny every feature.
void IGraphicsSystemSession::QueryGrantedFeatures(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    TipcReplyWords(ctx, {words[2], words[3]});
}

void IGraphicsSystemSession::GetSessionFlag(HLERequestContext& ctx) {
    TipcReplyWords(ctx, {0});
}

void IGraphicsSystemSession::AttachGpuAddressSpace(HLERequestContext& ctx) {
    m_address_spaces.insert(ctx.CommandBuffer()[2]);
    TipcReplyWords(ctx, {});
}

void IGraphicsSystemSession::RegisterClientHandle(HLERequestContext& ctx) {
    if (m_client_handle_registered) {
        TipcReplyResult(ctx, ResultUnknown);
        return;
    }
    m_client_handle_registered = true;
    TipcReplyWords(ctx, {});
}

void IGraphicsSystemSession::SetFeatureVersion(HLERequestContext& ctx) {
    LOG_INFO(Service, "nx2:gsv feature version {:#x}", ctx.CommandBuffer()[2]);
    TipcReplyWords(ctx, {});
}

void IGraphicsSystemSession::OpenSyncptSession(HLERequestContext& ctx) {
    ReturnRawSession(system, ctx, std::make_shared<ISyncptSession>(system));
}

void IGraphicsSystemSession::OpenVi2Session(HLERequestContext& ctx) {
    ReturnRawSession(system, ctx, std::make_shared<IVi2Session>(system, m_native_objects));
}

void IGraphicsSystemSession::OpenGpuSession(HLERequestContext& ctx) {
    ReturnRawSession(system, ctx, std::make_shared<IGpuSession>(system));
}

void IGraphicsSystemSession::OpenGpuTimeSession(HLERequestContext& ctx) {
    ReturnRawSession(system, ctx, std::make_shared<ISwitch2StubInterface>(system, "nx2:gpu_time"));
}

void IGraphicsSystemSession::OpenNvsrvSession(HLERequestContext& ctx) {
    auto nvdrv = system.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv", true);
    auto nvsrv = std::make_shared<Nvidia::NVDRV>(system, nvdrv->GetModule(), "nx2:nvsrv");
    nvsrv->InitializeForProcess(ctx.GetThread().GetOwnerKProcess());
    ReturnRawSession(system, ctx, std::move(nvsrv));
}

// 204(rw transfer memory, ro transfer memory, uint32_t version, uint32_t max syncpoints). To wait, the client makes
// its RW armed bit differ from the RO acknowledge bit, signals the first returned event and waits on the
// second until the server makes the bits equal again; it then rereads the value and rearms if needed.
void IGraphicsSystemSession::AttachSyncptMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const size_t data = TipcDataOffset(words);
    const uint32_t max_syncpoints = std::min<uint32_t>(words[data + 1], SYNCPT_MAX_COUNT);

    auto rw = ctx.GetObjectFromHandle<Kernel::KTransferMemory>(ctx.GetCopyHandle(0));
    auto ro = ctx.GetObjectFromHandle<Kernel::KTransferMemory>(ctx.GetCopyHandle(1));
    if (rw.IsNotNull() && ro.IsNotNull() && ro->GetSize() >= SYNCPT_RO_MIN_SIZE) {
        m_syncpt_memory = &ro->GetOwner()->GetMemory();
        m_syncpt_rw = rw->GetSourceAddress().GetValue();
        m_syncpt_ro = ro->GetSourceAddress().GetValue();
        m_syncpt_count = max_syncpoints;
        IMemory& memory = *m_syncpt_memory;
        memory.Write32(m_syncpt_ro + 0x00, SYNCPT_HEADER_VERSION);
        memory.Write32(m_syncpt_ro + 0x04, 0);
        memory.Write32(m_syncpt_ro + 0x08, max_syncpoints);
        memory.Write32(m_syncpt_ro + 0x0c, SYNCPT_VALUES_OFFSET);
        memory.Write32(m_syncpt_ro + 0x10, SYNCPT_RW_SUMMARY_OFFSET);
        memory.Write32(m_syncpt_ro + 0x14, SYNCPT_RO_SUMMARY_OFFSET);
        memory.Write32(m_syncpt_ro + 0x18, SYNCPT_RW_BITS_OFFSET);
        memory.Write32(m_syncpt_ro + 0x1c, SYNCPT_RO_BITS_OFFSET);
        UpdateSyncptValues(nullptr);
    } else {
        LOG_ERROR(Service, "nx2:gsv 204: missing syncpt transfer memory");
    }

    if (m_syncpt_events[0] == nullptr) {
        m_syncpt_events[0] = m_context.CreateEvent("nx2:gsv:SyncptRequest");
        m_syncpt_events[1] = m_context.CreateEvent("nx2:gsv:SyncptNotify");
    }
    if (m_syncpt_memory != nullptr && !m_syncpt_poll.joinable()) {
        // Not a timing event: those end in a spin, which at this rate would take a whole core
        m_syncpt_poll = std::jthread([this](std::stop_token stop_token) {
            Common::SetCurrentThreadName("SyncptPoll");
            while (!stop_token.stop_requested()) {
#ifdef _WIN32
                Common::Windows::SleepForOneTick();
#else
                std::this_thread::sleep_for(SYNCPT_POLL_INTERVAL);
#endif
                PollSyncpts();
            }
        });
    }
    IPC::ResponseBuilder rb{ctx, 2, 2, 0};
    rb.Push(ResultSuccess);
    // The client attaches the first handle writable and signals it.
    rb.PushCopyObjects(*m_syncpt_events[0]);
    rb.PushCopyObjects(m_syncpt_events[1]->GetReadableEvent());
}

void IGraphicsSystemSession::UpdateSyncptValues(std::array<uint64_t, 0x40>* changed_ids) {
    IVideo& video = system.GetVideo();
    const uint32_t count = std::min(m_syncpt_count, HOST_SYNCPOINT_COUNT);
    for (uint32_t id = 0; id < count; ++id) {
        const uint32_t value = video.GuestSyncpointValue(id);
        const uint64_t address = m_syncpt_ro + SYNCPT_VALUES_OFFSET + uint64_t{id} * 8;
        if (m_syncpt_memory->Read64(address) != value) {
            m_syncpt_memory->Write64(address, value);
        }
        if (changed_ids != nullptr && m_syncpt_polled_values[id] != value) {
            (*changed_ids)[id / 64] |= uint64_t{1} << (id % 64);
        }
        m_syncpt_polled_values[id] = value;
    }
}

// Acknowledges every armed wait, so the client rechecks its threshold against the current values; this
// keeps waits on syncpoints the emulator never advances from hanging.
void IGraphicsSystemSession::PollSyncpts() {
    if (m_syncpt_memory == nullptr) {
        return;
    }
    const uint32_t words = (m_syncpt_count + 63) / 64;
    std::array<uint64_t, 0x40> armed{};
    for (uint32_t w = 0; w < words; ++w) {
        armed[w] = m_syncpt_memory->Read64(m_syncpt_rw + SYNCPT_RW_BITS_OFFSET + w * 8);
    }
    std::array<uint64_t, 0x40> changed_ids{};
    UpdateSyncptValues(&changed_ids);
    bool acknowledged = false;
    for (uint32_t w = 0; w < words; ++w) {
        const uint64_t ro_address = m_syncpt_ro + SYNCPT_RO_BITS_OFFSET + w * 8;
        if (m_syncpt_memory->Read64(ro_address) != armed[w]) {
            m_syncpt_memory->Write64(ro_address, armed[w]);
            acknowledged = true;
        }
        if ((armed[w] & changed_ids[w]) != 0) {
            acknowledged = true;
        }
    }
    m_syncpt_memory->Write64(m_syncpt_ro + SYNCPT_RO_SUMMARY_OFFSET, m_syncpt_memory->Read64(m_syncpt_rw + SYNCPT_RW_SUMMARY_OFFSET));
    if (acknowledged) {
        m_syncpt_events[1]->Signal();
    }
}

// 1510(InterModuleUserImagePreference at words 2..17, uint32_t count): uint64_t size, uint64_t alignment.
void IGraphicsSystemSession::CalculateRequirements(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const NativeImageLayout layout = CalculateNativeImageRequirements(std::span<const uint32_t, 16>{words + 2, 16}, words[18]);
    TipcReplyWords(ctx, {static_cast<uint32_t>(layout.size), static_cast<uint32_t>(layout.size >> 32), static_cast<uint32_t>(layout.alignment), static_cast<uint32_t>(layout.alignment >> 32)});
}

// 111(mode uint8_t, size uint64_t) -> memory id.
void IGraphicsSystemSession::CreateNativeMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    std::scoped_lock lock{m_native_objects->mutex};
    const uint32_t id = m_native_objects->next_memory++;
    m_native_objects->memories[id] = {MakeU64(words[3], words[4]), 0};
    TipcReplyWords(ctx, {id});
}

void IGraphicsSystemSession::DestroyNativeMemory(HLERequestContext& ctx) {
    std::scoped_lock lock{m_native_objects->mutex};
    m_native_objects->memories.erase(ctx.CommandBuffer()[2]);
    TipcReplyWords(ctx, {});
}

// 114(memory id, address uint64_t, size uint64_t): the memory's CPU address, which is also its GPU address.
void IGraphicsSystemSession::BindNativeMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    BindMemory(words[2], MakeU64(words[3], words[4]), MakeU64(words[5], words[6]));
    TipcReplyWords(ctx, {});
}

// 423(memory id, address uint64_t, size uint64_t, parent memory id, parent offset uint64_t).
void IGraphicsSystemSession::BindNativeGpuMemory(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    BindMemory(words[2], MakeU64(words[3], words[4]), MakeU64(words[5], words[6]));
    TipcReplyWords(ctx, {});
}

void IGraphicsSystemSession::BindMemory(uint32_t id, uint64_t address, uint64_t size) {
    std::scoped_lock lock{m_native_objects->mutex};
    NativeObjects::Memory& memory = m_native_objects->memories[id];
    memory.address = address;
    if (memory.size == 0) {
        memory.size = size;
    }
}

// 429(image preference[16], image count, memory id) -> the handle of the pool's first image.
void IGraphicsSystemSession::CreateNativeImage(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    std::scoped_lock lock{m_native_objects->mutex};
    const uint32_t id = m_native_objects->next_image;
    NativeObjects::Image& image = m_native_objects->images[id];
    image.count = std::max<uint32_t>(words[18], 1);
    m_native_objects->next_image += image.count;
    image.memory = words[19];
    std::copy_n(words + 2, image.preference.size(), image.preference.begin());
    image.size = CalculateNativeImageLayout(words + 2).size;
    TipcReplyWords(ctx, {id});
}

void IGraphicsSystemSession::DestroyNativeImage(HLERequestContext& ctx) {
    std::scoped_lock lock{m_native_objects->decoder_write_mutex, m_native_objects->mutex};
    m_native_objects->images.erase(ctx.CommandBuffer()[2]);
    TipcReplyWords(ctx, {});
}

// 426 (map) and 428 (query) reply with the GPU address (426 only), the offset in its memory and an
// image descriptor: kind, block-linear flag, height log2 in GOBs, pitch in GOBs and size.
void IGraphicsSystemSession::QueryNativeImage(HLERequestContext& ctx) {
    constexpr uint32_t MAP_NATIVE_IMAGE = 426;
    const std::optional<NativeObjects::ImageLocation> location = [&] {
        std::scoped_lock lock{m_native_objects->mutex};
        return m_native_objects->Locate(ctx.CommandBuffer()[2]);
    }();
    const std::array<uint32_t, 16> preference = location ? location->preference : std::array<uint32_t, 16>{};
    const uint64_t offset = location ? location->offset : 0;
    const uint64_t gpu_address = location && ctx.GetCommand() == MAP_NATIVE_IMAGE ? location->address + offset : 0;
    const NativeImageLayout layout = CalculateNativeImageLayout(preference.data());

    std::vector<uint32_t> words(37);
    words[0] = static_cast<uint32_t>(gpu_address);
    words[1] = static_cast<uint32_t>(gpu_address >> 32);
    words[2] = static_cast<uint32_t>(offset);
    words[3] = static_cast<uint32_t>(offset >> 32);
    uint32_t* const descriptor = words.data() + 4;
    descriptor[0] = 1;
    descriptor[1] = preference[1];
    descriptor[2] = preference[2];
    descriptor[4] = layout.block_height_log2;
    descriptor[5] = static_cast<uint32_t>(layout.pitch / 64);
    descriptor[8] = 1;
    descriptor[9] = 1;
    descriptor[11] = static_cast<uint32_t>(layout.size);
    TipcReplyWords(ctx, words);
}

// 435(image preference[16], image count) -> the size of the image pool.
void IGraphicsSystemSession::CalculateNativeImageSize(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint64_t size = CalculateNativeImageLayout(words + 2).size * std::max<uint32_t>(words[18], 1);
    TipcReplyWords(ctx, {static_cast<uint32_t>(size), static_cast<uint32_t>(size >> 32)});
}

// 991(image preference[16], image count): uint64_t size, uint64_t alignment of the memory for the images.
void IGraphicsSystemSession::CalculateDecoderImageSize(HLERequestContext& ctx) {
    constexpr uint32_t ALIGNMENT = 0x2000;
    const uint32_t* words = ctx.CommandBuffer();
    const uint64_t size = CalculateDecoderImageLayout(words + 2).size * std::max<uint32_t>(words[18], 1);
    TipcReplyWords(ctx, {static_cast<uint32_t>(size), static_cast<uint32_t>(size >> 32), ALIGNMENT, 0});
}

// 911(image preference[16], image count, memory id) -> the first image's handle; the others follow it. The
// client destroys them one by one.
void IGraphicsSystemSession::CreateDecoderImages(HLERequestContext& ctx) {
    const uint32_t* words = ctx.CommandBuffer();
    const uint32_t count = std::max<uint32_t>(words[18], 1);
    NativeObjects::Image image{.memory = words[19], .is_decoder = true};
    std::copy_n(words + 2, image.preference.size(), image.preference.begin());
    image.size = CalculateDecoderImageLayout(words + 2).size;

    std::scoped_lock lock{m_native_objects->mutex};
    const uint32_t first = m_native_objects->next_image;
    for (uint32_t i = 0; i < count; ++i) {
        image.offset = i * image.size;
        m_native_objects->images[first + i] = image;
    }
    m_native_objects->next_image += count;
    TipcReplyWords(ctx, {first});
}

// 961(image) -> how the CPU reads it: the kind, then the offset in its memory and the pitch of each plane.
void IGraphicsSystemSession::DescribeDecoderImage(HLERequestContext& ctx) {
    constexpr uint32_t KIND_RGBA8 = 8;
    constexpr uint32_t KIND_BGRA8 = 9;
    constexpr uint32_t KIND_NV12 = 10;

    const std::optional<NativeObjects::ImageLocation> location = [&] {
        std::scoped_lock lock{m_native_objects->mutex};
        return m_native_objects->Locate(ctx.CommandBuffer()[2]);
    }();
    std::array<uint32_t, 32> words{};
    if (location && location->is_decoder) {
        const VideoStreamImage image = CalculateDecoderImageLayout(location->preference.data()).image;
        words[0] = image.format == VideoStreamFormat::Bgra8 ? KIND_BGRA8 : KIND_RGBA8;
        words[2] = static_cast<uint32_t>(location->offset);
        words[4] = static_cast<uint32_t>(image.pitch);
        if (image.format == VideoStreamFormat::Nv12) {
            words[0] = KIND_NV12;
            words[6] = static_cast<uint32_t>(location->offset + image.chromaOffset);
            words[8] = static_cast<uint32_t>(image.pitch);
        }
    }
    TipcReplyWords(ctx, words);
}

void IGraphicsSystemSession::OpenVideoDecoderSession(HLERequestContext& ctx) {
    ReturnRawSession(system, ctx, std::make_shared<IVideoDecoderSession>(system, m_native_objects, "nx2:vdec"));
}

} // namespace Service::Switch2
