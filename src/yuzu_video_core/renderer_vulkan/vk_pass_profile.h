// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdio>
#include <cstdlib>
#include <tuple>
#include <vector>

#include "yuzu_video_core/renderer_vulkan/vk_master_semaphore.h"
#include "yuzu_video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

// Diagnostic only. Instrument a private dispatch table for the worker's main
// command buffer. No callbacks or counter branches in normal draw recording.
class PassProfile {
    static constexpr uint32_t Slots = 64;
    static constexpr uint32_t Capacity = 4096;

    struct Segment {
        uint32_t frame{}, width{}, height{}, clears{};
        uint32_t draws{}, pipelines{}, descriptors{}, dynamic{}, dispatches{}, copies{}, barriers{};
        uint32_t broad{}, images{}, queries{};
        uint32_t download_width{}, download_height{};
        const char* transfer{"-"};
        uint64_t label{}; // TEMP: native program key of a dispatch
    };
    struct Batch {
        uint64_t tick{};
        uint32_t count{};
        std::vector<Segment> rows;
    };
    static inline thread_local PassProfile* worker{};
    static inline thread_local uint64_t next_label{}; // TEMP
    const Device& device;
    const MasterSemaphore& timeline;
    const vk::DeviceDispatch& original;
    vk::DeviceDispatch instrumented;
    vk::QueryPool pool;
    std::FILE* file{};
    std::array<Batch, Slots> batches{};
    std::array<uint64_t, Capacity> times{};
    uint64_t mask;
    double period;
    uint32_t head{}, tail{}, frame{}, skipped{};
    Segment current{};
    bool recording{};
    const bool detail = std::getenv("NXEMU_VK_PASS_DETAIL") != nullptr;
    const bool draw_detail = std::getenv("NXEMU_VK_PASS_DRAWS") != nullptr; // TEMP
    uint32_t pass_width{}, pass_height{};                                   // TEMP
    uint64_t bound_pipeline{};                                              // TEMP

    void Mark(VkCommandBuffer cmd, VkPipelineStageFlagBits stage) {
        Batch& batch = batches[tail % Slots];
        if (batch.count == Capacity) {
            return;
        }
        original.vkCmdWriteTimestamp(cmd, stage, *pool, (tail % Slots) * Capacity + batch.count);
        current.frame = frame;
        batch.rows.push_back(current);
        ++batch.count;
        current = {};
    }

    static void VKAPI_CALL BeginPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* info,
                                     VkSubpassContents contents) {
        worker->Mark(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        worker->current.width = info->renderArea.extent.width;
        worker->current.height = info->renderArea.extent.height;
        worker->current.clears = info->clearValueCount;
        worker->pass_width = info->renderArea.extent.width;   // TEMP
        worker->pass_height = info->renderArea.extent.height; // TEMP
        worker->original.vkCmdBeginRenderPass(cmd, info, contents);
    }
    static void VKAPI_CALL EndPass(VkCommandBuffer cmd) {
        worker->original.vkCmdEndRenderPass(cmd);
        worker->Mark(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        worker->pass_width = 0;  // TEMP
        worker->pass_height = 0; // TEMP
    }
    static void VKAPI_CALL Barrier(VkCommandBuffer cmd, VkPipelineStageFlags src,
                                   VkPipelineStageFlags dst, VkDependencyFlags flags,
                                   uint32_t nm, const VkMemoryBarrier* memory, uint32_t nb,
                                   const VkBufferMemoryBarrier* buffers, uint32_t ni,
                                   const VkImageMemoryBarrier* images) {
        ++worker->current.barriers;
        worker->current.broad += (dst & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) != 0;
        worker->current.images += ni;
        worker->original.vkCmdPipelineBarrier(cmd, src, dst, flags, nm, memory, nb, buffers, ni,
                                               images);
    }

    static void VKAPI_CALL Download(VkCommandBuffer cmd, VkImage src, VkImageLayout layout,
                                    VkBuffer dst, uint32_t count, const VkBufferImageCopy* regions) {
        worker->Mark(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        ++worker->current.copies;
        worker->current.transfer = "image_to_buffer";
        worker->current.download_width = regions[0].imageExtent.width;
        worker->current.download_height = regions[0].imageExtent.height;
        worker->original.vkCmdCopyImageToBuffer(cmd, src, layout, dst, count, regions);
        worker->Mark(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }

    enum class Transfer { None, Buffer, Upload, Image, Query, Blit, Resolve, Fill, Clear };
    static constexpr const char* Names[]{"-", "buffer", "buffer_to_image", "image", "query",
                                         "blit", "resolve", "fill", "clear"};

    template <auto Method, uint32_t Segment::*Counter, Transfer Kind, class... Args>
    static void VKAPI_CALL Count(VkCommandBuffer cmd, Args... args) {
        constexpr bool split = Counter == &Segment::dispatches || Counter == &Segment::copies;
        if (split && worker->detail) {
            worker->Mark(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        }
        if constexpr (Counter == &Segment::copies) {
            worker->current.transfer = worker->current.copies ? "mixed" : Names[static_cast<size_t>(Kind)];
        }
        if constexpr (Counter == &Segment::dispatches) {
            worker->current.label = next_label; // TEMP
        }
        if constexpr (Counter == &Segment::pipelines) { // TEMP
            worker->bound_pipeline = reinterpret_cast<uint64_t>(std::get<1>(std::tuple<Args...>{args...}));
        }
        ++(worker->current.*Counter);
        (worker->original.*Method)(cmd, args...);
        if constexpr (Counter == &Segment::draws) { // TEMP: one row per draw
            if (worker->draw_detail && worker->pass_width >= 1000) {
                worker->current.label = worker->bound_pipeline;
                worker->Mark(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
                worker->current.width = worker->pass_width;
                worker->current.height = worker->pass_height;
            }
        }
        if (split && worker->detail) {
            worker->Mark(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        }
    }
    template <auto Method, uint32_t Segment::*Counter, Transfer Kind = Transfer::None>
    void Track() {
        if (original.*Method) {
            instrumented.*Method = &Count<Method, Counter, Kind>;
        }
    }

    void Collect() {
        while (head != tail && timeline.IsFree(batches[head % Slots].tick)) {
            const Batch& batch = batches[head % Slots];
            const uint32_t first = (head % Slots) * Capacity;
            const VkResult result = device.GetLogical().GetQueryResults(
                *pool, first, batch.count, sizeof(times), times.data(), sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT);
            if (result == VK_SUCCESS && batch.count < Capacity) {
                for (uint32_t i = 1; i < batch.count; ++i) {
                    const Segment& row = batch.rows[i];
                    const double ns = static_cast<double>((times[i] - times[i - 1]) & mask) * period;
                    std::fprintf(file, "%u,%llu,%u,%.0f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s,%016llx\n",
                                 row.frame, static_cast<unsigned long long>(batch.tick), i, ns,
                                 row.width, row.height, row.clears, row.draws, row.pipelines,
                                 row.descriptors, row.dynamic, row.dispatches, row.copies,
                                 row.barriers, row.broad, row.images, row.queries,
                                 row.download_width, row.download_height, row.transfer,
                                 static_cast<unsigned long long>(row.label));
                }
            } else {
                ++skipped;
            }
            device.GetLogical().ResetQueryPool(*pool, first, batch.count);
            ++head;
        }
    }

public:
    PassProfile(const Device& device_, const MasterSemaphore& timeline_, uint64_t mask_, double period_)
        : device{device_}, timeline{timeline_}, original{device.GetDispatchLoader()},
          instrumented{original}, mask{mask_}, period{period_} {
        instrumented.vkCmdBeginRenderPass = BeginPass;
        instrumented.vkCmdEndRenderPass = EndPass;
        instrumented.vkCmdPipelineBarrier = Barrier;
        Track<&vk::DeviceDispatch::vkCmdDraw, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdDrawIndexed, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdDrawMultiIndexedEXT, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdDrawIndirect, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdDrawIndexedIndirect, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdDrawIndirectCount, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdDrawIndexedIndirectCount, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdDrawIndirectByteCountEXT, &Segment::draws>();
        Track<&vk::DeviceDispatch::vkCmdBindPipeline, &Segment::pipelines>();
        Track<&vk::DeviceDispatch::vkCmdBindDescriptorSets, &Segment::descriptors>();
        Track<&vk::DeviceDispatch::vkCmdPushDescriptorSetWithTemplateKHR, &Segment::descriptors>();
        Track<&vk::DeviceDispatch::vkCmdSetViewport, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetScissor, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetVertexInputEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetCullModeEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetDepthTestEnableEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetDepthWriteEnableEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetPrimitiveTopologyEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetColorBlendEnableEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetColorWriteMaskEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdSetDepthCompareOpEXT, &Segment::dynamic>();
        Track<&vk::DeviceDispatch::vkCmdCopyBuffer, &Segment::copies, Transfer::Buffer>();
        Track<&vk::DeviceDispatch::vkCmdCopyBufferToImage, &Segment::copies, Transfer::Upload>();
        Track<&vk::DeviceDispatch::vkCmdCopyImage, &Segment::copies, Transfer::Image>();
        instrumented.vkCmdCopyImageToBuffer = Download;
        Track<&vk::DeviceDispatch::vkCmdCopyQueryPoolResults, &Segment::copies, Transfer::Query>();
        Track<&vk::DeviceDispatch::vkCmdBlitImage, &Segment::copies, Transfer::Blit>();
        Track<&vk::DeviceDispatch::vkCmdResolveImage, &Segment::copies, Transfer::Resolve>();
        Track<&vk::DeviceDispatch::vkCmdFillBuffer, &Segment::copies, Transfer::Fill>();
        Track<&vk::DeviceDispatch::vkCmdClearColorImage, &Segment::copies, Transfer::Clear>();
        Track<&vk::DeviceDispatch::vkCmdDispatch, &Segment::dispatches>();
        Track<&vk::DeviceDispatch::vkCmdDispatchIndirect, &Segment::dispatches>();
        Track<&vk::DeviceDispatch::vkCmdBeginQuery, &Segment::queries>();
    }
    bool Open(const char* path) {
        const VkQueryPoolCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = Slots * Capacity,
        };
        const vk::DeviceDispatch& dispatch = device.GetDispatchLoader();
        const VkDevice logical = *device.GetLogical();
        VkQueryPool handle{};
        if (dispatch.vkCreateQueryPool(logical, &info, nullptr, &handle) != VK_SUCCESS) {
            return false;
        }
        pool = vk::QueryPool(handle, logical, dispatch);
        device.GetLogical().ResetQueryPool(*pool, 0, Slots * Capacity);
        file = std::fopen(path, "w");
        if (!file) {
            return false;
        }
        std::fputs("frame,tick,marker,ns,width,height,clear_values,draws,pipelines,descriptors,"
                   "dynamic,dispatches,copies,barriers,all_dest,image_barriers,queries,download_width,download_height,transfer,label\n", file);
        return true;
    }
    ~PassProfile() {
        if (file) {
            Collect();
            std::fprintf(stderr, "pass profile: %u skipped, %u pending submissions\n",
                         skipped, tail - head);
            std::fclose(file);
        }
    }
    static void Label(uint64_t value) { // TEMP
        next_label = value;
    }
    static void NextFrame() {
        if (worker) {
            ++worker->frame;
        }
    }
    void Begin(vk::CommandBuffer upload, vk::CommandBuffer& main) {
        Collect();
        if (tail - head == Slots) {
            ++skipped;
            return;
        }
        recording = true;
        Batch& batch = batches[tail % Slots];
        batch.rows.clear();
        batch.rows.reserve(Capacity);
        batch.count = 0;
        current = {};
        Mark(*upload, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        Mark(*main, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        main = vk::CommandBuffer(*main, instrumented);
    }
    void Activate() {
        worker = this;
    }
    void End(vk::CommandBuffer cmd, uint64_t tick) {
        if (recording) {
            Mark(*cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            batches[tail % Slots].tick = tick;
            ++tail;
            recording = false;
        }
    }
};
} // namespace Vulkan
