// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <sstream>

#include <boost/range/algorithm_ext/erase.hpp>

#include "common/scope_exit.h"
#include "module_common/assert_format.h"
#include "module_common/log.h"
#include "yuzu_common/common_funcs.h"
#include <cstdint>
#include "yuzu_common/guest_memory.h"
#include "common/scratch_buffer.h"
#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_handle_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_server_port.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/memory.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/save_state/archive.h"

namespace Service {

SessionRequestHandler::SessionRequestHandler(Kernel::KernelCore& kernel_, const char* service_name_)
    : kernel{kernel_} {}

SessionRequestHandler::~SessionRequestHandler() = default;

SessionRequestManager::SessionRequestManager(Kernel::KernelCore& kernel_,
                                             ServerManager& server_manager_)
    : kernel{kernel_}, server_manager{server_manager_} {}

SessionRequestManager::~SessionRequestManager() = default;

void SessionRequestManager::Serialize(SaveState::Archive& ar) {
    ar(convert_to_domain, is_domain, is_initialized_for_sm);
    ar.Handler(session_handler);
    domain_handlers.resize(ar.Count(domain_handlers.size()));
    for (SessionRequestHandlerPtr& handler : domain_handlers) {
        ar.Handler(handler);
    }
}

bool SessionRequestManager::HasSessionRequestHandler(const HLERequestContext& context) const {
    if (IsDomain() && context.HasDomainMessageHeader()) {
        const auto& message_header = context.GetDomainMessageHeader();
        const auto object_id = message_header.object_id;

        if (object_id > DomainHandlerCount()) {
            LOG_CRITICAL(IPC, "object_id {} is too big!", object_id);
            return false;
        }
        return !DomainHandler(object_id - 1).expired();
    } else {
        return session_handler != nullptr;
    }
}

Result SessionRequestManager::CompleteSyncRequest(Kernel::KServerSession* server_session,
                                                  HLERequestContext& context) {
    Result result = ResultSuccess;

    // If the session has been converted to a domain, handle the domain request
    if (this->HasSessionRequestHandler(context)) {
        if (IsDomain() && context.HasDomainMessageHeader()) {
            result = HandleDomainSyncRequest(server_session, context);
            // If there is no domain header, the regular session handler is used
        } else if (this->HasSessionHandler()) {
            // If this manager has an associated HLE handler, forward the request to it.
            context.SetTarget(this->SessionHandler());
            result = this->SessionHandler().HandleSyncRequest(*server_session, context);
        }
    } else {
        ASSERT_MSG(false, "Session handler is invalid, stubbing response!");
        IPC::ResponseBuilder rb(context, 2);
        rb.Push(ResultSuccess);
    }

    if (convert_to_domain) {
        ASSERT_MSG(!IsDomain(), "ServerSession is already a domain instance.");
        this->ConvertToDomain();
        convert_to_domain = false;
    }

    return result;
}

Result SessionRequestManager::HandleDomainSyncRequest(Kernel::KServerSession* server_session,
                                                      HLERequestContext& context) {
    if (!context.HasDomainMessageHeader()) {
        return ResultSuccess;
    }

    // Set domain handlers in HLE context, used for domain objects (IPC interfaces) as inputs
    ASSERT(context.GetManager().get() == this);

    // If there is a DomainMessageHeader, then this is CommandType "Request"
    const auto& domain_message_header = context.GetDomainMessageHeader();
    const uint32_t object_id{domain_message_header.object_id};
    switch (domain_message_header.command) {
    case IPC::DomainMessageHeader::CommandType::SendMessage:
        if (object_id > this->DomainHandlerCount()) {
            LOG_CRITICAL(IPC,
                         "object_id {} is too big! This probably means a recent service call "
                         "needed to return a new interface!",
                         object_id);
            ASSERT(false);
            return ResultSuccess; // Ignore error if asserts are off
        }
        if (auto strong_ptr = this->DomainHandler(object_id - 1).lock()) {
            context.SetTarget(*strong_ptr);
            return strong_ptr->HandleSyncRequest(*server_session, context);
        } else {
            ASSERT(false);
            return ResultSuccess;
        }

    case IPC::DomainMessageHeader::CommandType::CloseVirtualHandle: {
        LOG_DEBUG(IPC, "CloseVirtualHandle, object_id=0x{:08X}", object_id);

        this->CloseDomainHandler(object_id - 1);

        IPC::ResponseBuilder rb{context, 2};
        rb.Push(ResultSuccess);
        return ResultSuccess;
    }
    }

    LOG_CRITICAL(IPC, "Unknown domain command={}", domain_message_header.command.Value());
    ASSERT(false);
    return ResultSuccess;
}

HLERequestContext::HLERequestContext(Kernel::KernelCore& kernel_, Core::Memory::Memory& memory_,
                                     Kernel::KServerSession* server_session_,
                                     Kernel::KThread* thread_, uint64_t command_buffer_address_,
                                     Kernel::KSessionRequest* request_)
    : server_session(server_session_), thread(thread_),
      session_request(request_), command_buffer_address(command_buffer_address_), kernel{kernel_}, memory{memory_} {
    // A service may retain a request after the client closes its session.
    thread->Open();
    server_session->Open();
    session_request->Open();
    defer_response_buffers = kernel.System().CoreTiming().CpuHleSynchronizationEnabled();
    cmd_buf[0] = 0;
}

HLERequestContext::HLERequestContext(Kernel::KernelCore& kernel_, Core::Memory::Memory& memory_,
                                     Kernel::KServerSession* server_session_,
                                     SaveState::Replay& replay_)
    : server_session(server_session_), kernel{kernel_}, memory{memory_}, replay{&replay_},
      origin_request{replay_.request} {
    server_session->Open();
    cmd_buf[0] = 0;
}

HLERequestContext::~HLERequestContext() {
    ClearOutgoingObjects();
    if (session_request) {
        session_request->Close();
    }
    if (thread) {
        thread->Close();
    }
    server_session->Close();
}

std::shared_ptr<const SaveState::Request> HLERequestContext::GetOriginRequest() {
    if (origin_request) {
        return origin_request;
    }
    // The guest still has the request: the reply is only written once the handler is done.
    const std::shared_ptr<SaveState::Request> request = std::make_shared<SaveState::Request>();
    if (target) {
        request->target = target->GetOrigin();
    }
    memory.ReadBlock(command_buffer_address, request->command.data(), sizeof(request->command));
    request->is_domain = GetManager()->IsDomain();
    for (std::size_t i = 0; i < buffer_a_descriptors.size(); ++i) {
        const std::span<const uint8_t> data = ReadBufferA(i);
        request->buffers_a.emplace_back(data.begin(), data.end());
    }
    for (std::size_t i = 0; i < buffer_x_descriptors.size(); ++i) {
        const std::span<const uint8_t> data = ReadBufferX(i);
        request->buffers_x.emplace_back(data.begin(), data.end());
    }
    for (const Handle handle : incoming_copy_handles) {
        request->objects.emplace_back(GetIncomingObject(handle).GetPointerUnsafe());
    }
    origin_request = request;
    return origin_request;
}

Kernel::KScopedAutoObject<Kernel::KAutoObject> HLERequestContext::GetIncomingObject(
    Handle handle) const {
    if (!replay) {
        return client_handle_table->GetObjectForIpc(handle, thread);
    }
    const std::vector<Handle>::const_iterator found = std::ranges::find(incoming_copy_handles, handle);
    const std::size_t index = static_cast<std::size_t>(found - incoming_copy_handles.begin());
    return index < replay->objects.size() ? replay->objects[index] : nullptr;
}

void HLERequestContext::AddMoveObject(Kernel::KAutoObject* object) {
    outgoing_move_objects.emplace_back(object);
}

void HLERequestContext::AddDomainObject(SessionRequestHandlerPtr object) {
    if (replay) {
        replay->handlers.emplace_back(object);
    } else if (object) {
        SaveState::OriginLog::Returned(*this, *object);
    } else {
        NextHandlerOutput();
    }
    outgoing_domain_objects.emplace_back(std::move(object));
}

void HLERequestContext::AddCopyObject(Kernel::KAutoObject* object) {
    // Retain copied objects until reply publication or request cancellation.
    if (object) object->Open();
    outgoing_copy_objects.emplace_back(object);
}

// ResponseBuilder may reset handles after a handler has already written its
// response buffers. Those buffers belong to the request and survive this reset.
void HLERequestContext::ClearOutgoingObjects() {
    for (auto* object : outgoing_move_objects) if (object) object->Close();
    for (auto* object : outgoing_copy_objects) if (object) object->Close();
    outgoing_move_objects.clear();
    outgoing_copy_objects.clear();
    outgoing_domain_objects.clear();
    handler_outputs = 0;
    if (replay) {
        replay->handlers.clear();
    }
}

void HLERequestContext::ParseCommandBuffer(u32_le* src_cmdbuf, bool incoming) {
    IPC::RequestParser rp(src_cmdbuf);
    command_header = rp.PopRaw<IPC::CommandHeader>();

    if (command_header->IsCloseCommand()) {
        // Close does not populate the rest of the IPC header
        return;
    }

    // If handle descriptor is present, add size of it
    if (command_header->enable_handle_descriptor) {
        handle_descriptor_header = rp.PopRaw<IPC::HandleDescriptorHeader>();
        if (handle_descriptor_header->send_current_pid) {
            pid = replay ? replay->process_id : thread->GetOwnerKProcess()->GetProcessId();
            rp.Skip(2, false);
        }
        if (incoming) {
            // Populate the object lists with the data in the IPC request.
            incoming_copy_handles.reserve(handle_descriptor_header->num_handles_to_copy);
            incoming_move_handles.reserve(handle_descriptor_header->num_handles_to_move);

            for (uint32_t handle = 0; handle < handle_descriptor_header->num_handles_to_copy; ++handle) {
                incoming_copy_handles.push_back(rp.Pop<Handle>());
            }
            for (uint32_t handle = 0; handle < handle_descriptor_header->num_handles_to_move; ++handle) {
                incoming_move_handles.push_back(rp.Pop<Handle>());
            }
        } else {
            // For responses we just ignore the handles, they're empty and will be populated when
            // translating the response.
            rp.Skip(handle_descriptor_header->num_handles_to_copy, false);
            rp.Skip(handle_descriptor_header->num_handles_to_move, false);
        }
    }

    buffer_x_descriptors.reserve(command_header->num_buf_x_descriptors);
    buffer_a_descriptors.reserve(command_header->num_buf_a_descriptors);
    buffer_b_descriptors.reserve(command_header->num_buf_b_descriptors);
    buffer_w_descriptors.reserve(command_header->num_buf_w_descriptors);

    for (uint32_t i = 0; i < command_header->num_buf_x_descriptors; ++i) {
        buffer_x_descriptors.push_back(rp.PopRaw<IPC::BufferDescriptorX>());
    }
    for (uint32_t i = 0; i < command_header->num_buf_a_descriptors; ++i) {
        buffer_a_descriptors.push_back(rp.PopRaw<IPC::BufferDescriptorABW>());
    }
    for (uint32_t i = 0; i < command_header->num_buf_b_descriptors; ++i) {
        buffer_b_descriptors.push_back(rp.PopRaw<IPC::BufferDescriptorABW>());
    }
    for (uint32_t i = 0; i < command_header->num_buf_w_descriptors; ++i) {
        buffer_w_descriptors.push_back(rp.PopRaw<IPC::BufferDescriptorABW>());
    }

    const auto buffer_c_offset = rp.GetCurrentOffset() + command_header->data_size;

    if (!command_header->IsTipc()) {
        // Padding to align to 16 bytes
        rp.AlignWithPadding();

        if (GetManager()->IsDomain() &&
            ((command_header->type == IPC::CommandType::Request ||
              command_header->type == IPC::CommandType::RequestWithContext) ||
             !incoming)) {
            // If this is an incoming message, only CommandType "Request" has a domain header
            // All outgoing domain messages have the domain header, if only incoming has it
            if (incoming || domain_message_header) {
                domain_message_header = rp.PopRaw<IPC::DomainMessageHeader>();
            } else {
                if (GetManager()->IsDomain()) {
                    LOG_WARNING(IPC, "Domain request has no DomainMessageHeader!");
                }
            }
        }

        data_payload_header = rp.PopRaw<IPC::DataPayloadHeader>();

        data_payload_offset = rp.GetCurrentOffset();

        if (domain_message_header &&
            domain_message_header->command ==
                IPC::DomainMessageHeader::CommandType::CloseVirtualHandle) {
            // CloseVirtualHandle command does not have SFC* or any data
            return;
        }

        if (incoming) {
            ASSERT(data_payload_header->magic == Common::MakeMagic('S', 'F', 'C', 'I'));
        } else {
            ASSERT(data_payload_header->magic == Common::MakeMagic('S', 'F', 'C', 'O'));
        }
    }

    rp.SetCurrentOffset(buffer_c_offset);

    // For Inline buffers, the response data is written directly to buffer_c_offset
    // and in this case we don't have any BufferDescriptorC on the request.
    if (command_header->buf_c_descriptor_flags >
        IPC::CommandHeader::BufferDescriptorCFlag::InlineDescriptor) {
        if (command_header->buf_c_descriptor_flags ==
            IPC::CommandHeader::BufferDescriptorCFlag::OneDescriptor) {
            buffer_c_descriptors.push_back(rp.PopRaw<IPC::BufferDescriptorC>());
        } else {
            uint32_t num_buf_c_descriptors =
                static_cast<uint32_t>(command_header->buf_c_descriptor_flags.Value()) - 2;

            // This is used to detect possible underflows, in case something is broken
            // with the two ifs above and the flags value is == 0 || == 1.
            ASSERT(num_buf_c_descriptors < 14);

            for (uint32_t i = 0; i < num_buf_c_descriptors; ++i) {
                buffer_c_descriptors.push_back(rp.PopRaw<IPC::BufferDescriptorC>());
            }
        }
    }

    rp.SetCurrentOffset(data_payload_offset);

    command = rp.Pop<u32_le>();
    rp.Skip(1, false); // The command is actually a uint64_t, but we don't use the high part.
}

Result HLERequestContext::PopulateFromIncomingCommandBuffer(u32_le* src_cmdbuf) {
    if (!replay) {
        client_handle_table = &thread->GetOwnerKProcess()->GetHandleTable();
    }

    ParseCommandBuffer(src_cmdbuf, true);

    if (command_header->IsCloseCommand()) {
        // Close does not populate the rest of the IPC header
        return ResultSuccess;
    }

    std::copy_n(src_cmdbuf, IPC::COMMAND_BUFFER_LENGTH, cmd_buf.begin());

    return ResultSuccess;
}

Result HLERequestContext::WriteToOutgoingCommandBuffer() {
    R_UNLESS(!response_write_failed, Kernel::ResultInvalidCurrentMemory);
    auto current_offset = handles_offset;
    auto& owner_process = *thread->GetOwnerKProcess();
    auto& handle_table = owner_process.GetHandleTable();

    IpcHandleRollback rollback{handle_table, outgoing_copy_objects.size() + outgoing_move_objects.size()};

    for (auto& object : outgoing_copy_objects) {
        Handle handle{};
        if (object) {
            R_TRY(handle_table.Add(&handle, object));
            rollback.Track(handle);
        }
        cmd_buf[current_offset++] = handle;
    }
    for (auto& object : outgoing_move_objects) {
        Handle handle{};
        if (object) {
            R_TRY(handle_table.Add(&handle, object));
            rollback.Track(handle);
        }
        cmd_buf[current_offset++] = handle;
    }

    // Write the domain objects to the command buffer, these go after the raw untranslated data.
    // TODO(Subv): This completely ignores C buffers.

    const auto request_manager = GetManager();
    if (request_manager->IsDomain()) {
        // Allocate before exposing IDs. Handlers enter the domain only after
        // every memory write succeeds; the scheduler lock serializes clones.
        request_manager->ReserveDomainHandlers(outgoing_domain_objects.size());
        auto domain_count = request_manager->DomainHandlerCount();
        current_offset = domain_offset - static_cast<uint32_t>(outgoing_domain_objects.size());
        for (auto& object : outgoing_domain_objects) {
            if (object) {
                cmd_buf[current_offset++] = static_cast<u32_le>(++domain_count);
            } else {
                cmd_buf[current_offset++] = 0;
            }
        }
    }

    // Copy the translated command buffer back into the thread's command buffer area.
    R_UNLESS(response_writes.PublishTo([&](uint64_t address, std::span<const uint8_t> data) {
        return memory.WriteBlock(Common::ProcessAddress{address}, data.data(), data.size());
    }), Kernel::ResultInvalidCurrentMemory);
    R_UNLESS(memory.WriteBlock(Common::ProcessAddress{command_buffer_address}, cmd_buf.data(),
                              write_size * sizeof(uint32_t)), Kernel::ResultInvalidCurrentMemory);
    if (request_manager->IsDomain()) {
        for (auto& object : outgoing_domain_objects) {
            if (object) request_manager->AppendDomainHandler(std::move(object));
        }
    }
    rollback.Commit();
    ClearOutgoingObjects();

    return ResultSuccess;
}

std::vector<uint8_t> HLERequestContext::ReadBufferCopy(std::size_t buffer_index) const {
    if (replay) {
        const std::span<const uint8_t> data = ReadBuffer(buffer_index);
        return {data.begin(), data.end()};
    }
    const bool is_buffer_a{BufferDescriptorA().size() > buffer_index &&
                           BufferDescriptorA()[buffer_index].Size()};
    if (is_buffer_a) {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorA().size() > buffer_index, { return {}; },
            "BufferDescriptorA invalid buffer_index {}", buffer_index);
        std::vector<uint8_t> buffer(BufferDescriptorA()[buffer_index].Size());
        memory.ReadBlock(BufferDescriptorA()[buffer_index].Address(), buffer.data(), buffer.size());
        return buffer;
    } else {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorX().size() > buffer_index, { return {}; },
            "BufferDescriptorX invalid buffer_index {}", buffer_index);
        std::vector<uint8_t> buffer(BufferDescriptorX()[buffer_index].Size());
        memory.ReadBlock(BufferDescriptorX()[buffer_index].Address(), buffer.data(), buffer.size());
        return buffer;
    }
}

std::span<const uint8_t> HLERequestContext::ReadBufferA(std::size_t buffer_index) const {
    if (replay) {
        const std::vector<std::vector<uint8_t>>& buffers = replay->request->buffers_a;
        return buffer_index < buffers.size() ? buffers[buffer_index] : std::span<const uint8_t>{};
    }
    Core::Memory::CpuGuestMemory<uint8_t, GuestMemoryFlags::UnsafeRead> gm(memory, 0, 0);

    ASSERT_OR_EXECUTE_MSG(
        BufferDescriptorA().size() > buffer_index, { return {}; },
        "BufferDescriptorA invalid buffer_index {}", buffer_index);
    return gm.Read(BufferDescriptorA()[buffer_index].Address(),
                   BufferDescriptorA()[buffer_index].Size(), &read_buffer_data_a[buffer_index]);
}

std::span<const uint8_t> HLERequestContext::ReadBufferX(std::size_t buffer_index) const {
    if (replay) {
        const std::vector<std::vector<uint8_t>>& buffers = replay->request->buffers_x;
        return buffer_index < buffers.size() ? buffers[buffer_index] : std::span<const uint8_t>{};
    }
    Core::Memory::CpuGuestMemory<uint8_t, GuestMemoryFlags::UnsafeRead> gm(memory, 0, 0);

    ASSERT_OR_EXECUTE_MSG(
        BufferDescriptorX().size() > buffer_index, { return {}; },
        "BufferDescriptorX invalid buffer_index {}", buffer_index);
    return gm.Read(BufferDescriptorX()[buffer_index].Address(),
                   BufferDescriptorX()[buffer_index].Size(), &read_buffer_data_x[buffer_index]);
}

std::span<const uint8_t> HLERequestContext::ReadBuffer(std::size_t buffer_index) const {
    if (replay) {
        const std::span<const uint8_t> data = ReadBufferA(buffer_index);
        return data.empty() ? ReadBufferX(buffer_index) : data;
    }
    Core::Memory::CpuGuestMemory<uint8_t, GuestMemoryFlags::UnsafeRead> gm(memory, 0, 0);

    const bool is_buffer_a{BufferDescriptorA().size() > buffer_index &&
                           BufferDescriptorA()[buffer_index].Size()};
    const bool is_buffer_x{BufferDescriptorX().size() > buffer_index &&
                           BufferDescriptorX()[buffer_index].Size()};

    if (is_buffer_a && is_buffer_x) {
        LOG_WARNING(Input, "Both buffer descriptors are available a.size={}, x.size={}",
                    BufferDescriptorA()[buffer_index].Size(),
                    BufferDescriptorX()[buffer_index].Size());
    }

    if (is_buffer_a) {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorA().size() > buffer_index, { return {}; },
            "BufferDescriptorA invalid buffer_index {}", buffer_index);
        return gm.Read(BufferDescriptorA()[buffer_index].Address(),
                       BufferDescriptorA()[buffer_index].Size(), &read_buffer_data_a[buffer_index]);
    } else {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorX().size() > buffer_index, { return {}; },
            "BufferDescriptorX invalid buffer_index {}", buffer_index);
        return gm.Read(BufferDescriptorX()[buffer_index].Address(),
                       BufferDescriptorX()[buffer_index].Size(), &read_buffer_data_x[buffer_index]);
    }
}

std::size_t HLERequestContext::WriteBuffer(const void* buffer, std::size_t size,
                                           std::size_t buffer_index) const {
    if (size == 0) {
        LOG_WARNING(Core, "skip empty buffer write");
        return 0;
    }

    const bool is_buffer_b{BufferDescriptorB().size() > buffer_index &&
                           BufferDescriptorB()[buffer_index].Size()};
    const std::size_t buffer_size{GetWriteBufferSize(buffer_index)};
    if (size > buffer_size) {
        LOG_CRITICAL(Core, "size ({:016X}) is greater than buffer_size ({:016X})", size,
                     buffer_size);
        size = buffer_size; // TODO(bunnei): This needs to be HW tested
    }

    if (is_buffer_b) {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorB().size() > buffer_index &&
                BufferDescriptorB()[buffer_index].Size() >= size,
            { return 0; }, "BufferDescriptorB is invalid, index={}, size={}", buffer_index, size);
        return WriteBufferB(buffer, size, buffer_index);
    } else {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorC().size() > buffer_index &&
                BufferDescriptorC()[buffer_index].Size() >= size,
            { return 0; }, "BufferDescriptorC is invalid, index={}, size={}", buffer_index, size);
        return WriteBufferC(buffer, size, buffer_index);
    }
}

std::size_t HLERequestContext::WriteBufferB(const void* buffer, std::size_t size,
                                            std::size_t buffer_index) const {
    if (buffer_index >= BufferDescriptorB().size() || size == 0) {
        return 0;
    }

    const auto buffer_size{BufferDescriptorB()[buffer_index].Size()};
    if (size > buffer_size) {
        LOG_CRITICAL(Core, "size ({:016X}) is greater than buffer_size ({:016X})", size,
                     buffer_size);
        size = buffer_size; // TODO(bunnei): This needs to be HW tested
    }

    const auto address = BufferDescriptorB()[buffer_index].Address();
    if (defer_response_buffers) response_writes.Add(address, buffer, size);
    else return WriteResponseBuffer(address, buffer, size);
    return size;
}

std::size_t HLERequestContext::WriteBufferC(const void* buffer, std::size_t size,
                                            std::size_t buffer_index) const {
    if (buffer_index >= BufferDescriptorC().size() || size == 0) {
        return 0;
    }

    const auto buffer_size{BufferDescriptorC()[buffer_index].Size()};
    if (size > buffer_size) {
        LOG_CRITICAL(Core, "size ({:016X}) is greater than buffer_size ({:016X})", size,
                     buffer_size);
        size = buffer_size; // TODO(bunnei): This needs to be HW tested
    }

    const auto address = BufferDescriptorC()[buffer_index].Address();
    if (defer_response_buffers) response_writes.Add(address, buffer, size);
    else return WriteResponseBuffer(address, buffer, size);
    return size;
}

std::size_t HLERequestContext::WriteBuffer(Common::ScratchBuffer<uint8_t>&& buffer, std::size_t index) const {
    if (BufferDescriptorB().size() > index && BufferDescriptorB()[index].Size())
        return WriteBufferB(std::move(buffer), index);
    return WriteBufferC(std::move(buffer), index);
}

std::size_t HLERequestContext::WriteBufferB(Common::ScratchBuffer<uint8_t>&& buffer, std::size_t index) const {
    if (index >= BufferDescriptorB().size() || buffer.size() == 0) return 0;
    buffer.resize_destructive(std::min(buffer.size(), static_cast<size_t>(BufferDescriptorB()[index].Size())));
    const auto size = buffer.size();
    if (defer_response_buffers) response_writes.Add(BufferDescriptorB()[index].Address(), std::move(buffer));
    else return WriteResponseBuffer(BufferDescriptorB()[index].Address(), buffer.data(), size);
    return size;
}

std::size_t HLERequestContext::WriteBufferPooled(Common::ScratchBuffer<uint8_t>&& buffer,
    std::size_t index, const std::shared_ptr<IpcResponseBufferPool>& pool) const {
    if (!defer_response_buffers) return WriteBuffer(std::move(buffer), index);
    const bool is_b = BufferDescriptorB().size() > index && BufferDescriptorB()[index].Size();
    if (!is_b && index >= BufferDescriptorC().size()) return 0;
    const auto size = std::min(buffer.size(), GetWriteBufferSize(index));
    if (!size) return 0;
    buffer.resize_destructive(size);
    const auto address = is_b ? BufferDescriptorB()[index].Address() : BufferDescriptorC()[index].Address();
    response_writes.Add(address, std::move(buffer), pool);
    return size;
}

std::size_t HLERequestContext::WriteBufferC(Common::ScratchBuffer<uint8_t>&& buffer, std::size_t index) const {
    if (index >= BufferDescriptorC().size() || buffer.size() == 0) return 0;
    buffer.resize_destructive(std::min(buffer.size(), static_cast<size_t>(BufferDescriptorC()[index].Size())));
    const auto size = buffer.size();
    if (defer_response_buffers) response_writes.Add(BufferDescriptorC()[index].Address(), std::move(buffer));
    else return WriteResponseBuffer(BufferDescriptorC()[index].Address(), buffer.data(), size);
    return size;
}

std::size_t HLERequestContext::WriteResponseBuffer(uint64_t address, const void* buffer,
                                                 std::size_t size) const {
    if (replay) {
        return size;
    }
    // Direct writes must obey cancellation too, independently of CPU/HLE timing.
    // Bound each critical section without adding a staging copy to this path.
    constexpr std::size_t MaxCopySize = 64 * 1024;
    if (size > std::numeric_limits<uint64_t>::max() - address) {
        response_write_failed = true;
        return 0;
    }
    const uint8_t* source = static_cast<const uint8_t*>(buffer);
    std::size_t written = 0;
    while (written < size) {
        Kernel::KScopedSchedulerLock sl{kernel};
        if (!kernel.System().IsPoweredOn() || server_session->GetParent()->IsClientClosed() ||
            !session_request->CanPublishHleReply()) {
            break;
        }
        const auto amount = std::min(size - written, MaxCopySize);
        if (!memory.WriteBlock(Common::ProcessAddress{address + written}, source + written, amount)) {
            break;
        }
        written += amount;
    }
    response_write_failed |= written != size;
    return written;
}

std::size_t HLERequestContext::GetReadBufferSize(std::size_t buffer_index) const {
    const bool is_buffer_a{BufferDescriptorA().size() > buffer_index &&
                           BufferDescriptorA()[buffer_index].Size()};
    if (is_buffer_a) {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorA().size() > buffer_index, { return 0; },
            "BufferDescriptorA invalid buffer_index {}", buffer_index);
        return BufferDescriptorA()[buffer_index].Size();
    } else {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorX().size() > buffer_index, { return 0; },
            "BufferDescriptorX invalid buffer_index {}", buffer_index);
        return BufferDescriptorX()[buffer_index].Size();
    }
}

std::size_t HLERequestContext::GetWriteBufferSize(std::size_t buffer_index) const {
    const bool is_buffer_b{BufferDescriptorB().size() > buffer_index &&
                           BufferDescriptorB()[buffer_index].Size()};
    if (is_buffer_b) {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorB().size() > buffer_index, { return 0; },
            "BufferDescriptorB invalid buffer_index {}", buffer_index);
        return BufferDescriptorB()[buffer_index].Size();
    } else {
        ASSERT_OR_EXECUTE_MSG(
            BufferDescriptorC().size() > buffer_index, { return 0; },
            "BufferDescriptorC invalid buffer_index {}", buffer_index);
        return BufferDescriptorC()[buffer_index].Size();
    }
    return 0;
}

void HLERequestContext::LoadWriteBuffer(void* buffer, std::size_t size,
                                        std::size_t buffer_index) const {
    if (size == 0) {
        return;
    }
    if (replay) {
        std::memset(buffer, 0, size);
        return;
    }
    const bool is_buffer_b{BufferDescriptorB().size() > buffer_index &&
                           BufferDescriptorB()[buffer_index].Size()};
    const uint64_t address{is_buffer_b ? BufferDescriptorB()[buffer_index].Address()
                                  : BufferDescriptorC()[buffer_index].Address()};
    memory.ReadBlockUnsafe(address, buffer, size);
}

bool HLERequestContext::CanReadBuffer(std::size_t buffer_index) const {
    const bool is_buffer_a{BufferDescriptorA().size() > buffer_index &&
                           BufferDescriptorA()[buffer_index].Size()};

    if (is_buffer_a) {
        return BufferDescriptorA().size() > buffer_index;
    } else {
        return BufferDescriptorX().size() > buffer_index;
    }
}

bool HLERequestContext::CanWriteBuffer(std::size_t buffer_index) const {
    const bool is_buffer_b{BufferDescriptorB().size() > buffer_index &&
                           BufferDescriptorB()[buffer_index].Size()};

    if (is_buffer_b) {
        return BufferDescriptorB().size() > buffer_index;
    } else {
        return BufferDescriptorC().size() > buffer_index;
    }
}

void HLERequestContext::AddMoveInterface(SessionRequestHandlerPtr s) {
    if (replay) {
        replay->handlers.emplace_back(std::move(s));
        AddMoveObject(nullptr);
        return;
    }
    if (s) {
        SaveState::OriginLog::Returned(*this, *s);
    } else {
        NextHandlerOutput();
    }
    ASSERT(Kernel::GetCurrentProcess(kernel).GetResourceLimit()->Reserve(
        Kernel::LimitableResource::SessionCountMax, 1));

    auto* session = Kernel::KSession::Create(kernel);
    session->Initialize(nullptr, 0);
    Kernel::KSession::Register(kernel, session);

    auto& server = manager.lock()->GetServerManager();
    auto next_manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    next_manager->SetSessionHandler(std::move(s));
    server.RegisterSession(&session->GetServerSession(), next_manager);

    AddMoveObject(&session->GetClientSession());
}

std::string HLERequestContext::Description() const {
    if (!command_header) {
        return "No command header available";
    }
    std::ostringstream s;
    s << "IPC::CommandHeader: Type:" << static_cast<uint32_t>(command_header->type.Value());
    s << ", X(Pointer):" << command_header->num_buf_x_descriptors;
    if (command_header->num_buf_x_descriptors) {
        s << '[';
        for (uint64_t i = 0; i < command_header->num_buf_x_descriptors; ++i) {
            s << "0x" << std::hex << BufferDescriptorX()[i].Size();
            if (i < command_header->num_buf_x_descriptors - 1)
                s << ", ";
        }
        s << ']';
    }
    s << ", A(Send):" << command_header->num_buf_a_descriptors;
    if (command_header->num_buf_a_descriptors) {
        s << '[';
        for (uint64_t i = 0; i < command_header->num_buf_a_descriptors; ++i) {
            s << "0x" << std::hex << BufferDescriptorA()[i].Size();
            if (i < command_header->num_buf_a_descriptors - 1)
                s << ", ";
        }
        s << ']';
    }
    s << ", B(Receive):" << command_header->num_buf_b_descriptors;
    if (command_header->num_buf_b_descriptors) {
        s << '[';
        for (uint64_t i = 0; i < command_header->num_buf_b_descriptors; ++i) {
            s << "0x" << std::hex << BufferDescriptorB()[i].Size();
            if (i < command_header->num_buf_b_descriptors - 1)
                s << ", ";
        }
        s << ']';
    }
    s << ", C(ReceiveList):" << BufferDescriptorC().size();
    if (!BufferDescriptorC().empty()) {
        s << '[';
        for (uint64_t i = 0; i < BufferDescriptorC().size(); ++i) {
            s << "0x" << std::hex << BufferDescriptorC()[i].Size();
            if (i < BufferDescriptorC().size() - 1)
                s << ", ";
        }
        s << ']';
    }
    s << ", data_size:" << command_header->data_size.Value();

    return s.str();
}

} // namespace Service
