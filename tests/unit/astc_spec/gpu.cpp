// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Manual headless test of the ASTC compute decoder (astc_decoder.comp).
// - "spec": the hand-encoded blocks of astc_blocks.h against the ASTC specification.
// - "fuzz": random blocks of every block size, GPU against the CPU decoder.
// - "bench": decode time of a large texture, GPU timestamps.
// Needs a Vulkan device; uses its own minimal Vulkan setup.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "astc_blocks.h"
#include "yuzu_common/common_types.h"
#include "yuzu_video_core/host_shaders/astc_decoder_comp_spv.h"
#include "yuzu_video_core/textures/astc.h"

namespace {

#define VK_CHECK(x)                                                                                \
    do {                                                                                           \
        const VkResult r_ = (x);                                                                   \
        if (r_ != VK_SUCCESS) {                                                                    \
            std::fprintf(stderr, "%s failed: %d\n", #x, r_);                                     \
            std::exit(2);                                                                          \
        }                                                                                          \
    } while (0)

struct PushConstants {
    uint32_t block_dims[2];
    uint32_t layer_stride;
    uint32_t block_size;
    uint32_t x_shift;
    uint32_t block_height;
    uint32_t block_height_mask;
    uint32_t is_srgb;
};

struct Buffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    void* mapped{};
    VkDeviceSize size{};
};

struct Gpu {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    uint32_t family{};
    VkPhysicalDeviceMemoryProperties mem_props{};
    float timestamp_period{};
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    VkDescriptorPool pool{};
    VkCommandPool cmd_pool{};
    VkQueryPool queries{};

    uint32_t FindMemory(uint32_t bits, VkMemoryPropertyFlags flags) const {
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & flags) == flags) {
                return i;
            }
        }
        std::fprintf(stderr, "no memory type\n");
        std::exit(2);
    }

    Buffer MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage) const {
        Buffer b{};
        b.size = size;
        const VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, usage,
                                    VK_SHARING_MODE_EXCLUSIVE};
        VK_CHECK(vkCreateBuffer(device, &ci, nullptr, &b.buffer));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, b.buffer, &req);
        const VkMemoryAllocateInfo ai{
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size,
            FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        VK_CHECK(vkAllocateMemory(device, &ai, nullptr, &b.memory));
        VK_CHECK(vkBindBufferMemory(device, b.buffer, b.memory, 0));
        VK_CHECK(vkMapMemory(device, b.memory, 0, size, 0, &b.mapped));
        return b;
    }

    void Free(Buffer& b) const {
        vkUnmapMemory(device, b.memory);
        vkDestroyBuffer(device, b.buffer, nullptr);
        vkFreeMemory(device, b.memory, nullptr);
    }

    void Init() {
        const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "astc_spec", 1,
                                    nullptr, 0, VK_API_VERSION_1_1};
        const VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
        VK_CHECK(vkCreateInstance(&ici, nullptr, &instance));
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance, &count, nullptr);
        std::vector<VkPhysicalDevice> devices(count);
        vkEnumeratePhysicalDevices(instance, &count, devices.data());
        for (VkPhysicalDevice d : devices) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(d, &p);
            if (!physical || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                physical = d;
                timestamp_period = p.limits.timestampPeriod;
                std::printf("device: %s\n", p.deviceName);
            }
        }
        vkGetPhysicalDeviceMemoryProperties(physical, &mem_props);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        for (uint32_t i = 0; i < count; ++i) {
            if (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                family = i;
                break;
            }
        }
        const float priority = 1.0f;
        const VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0,
                                          family, 1, &priority};
        const VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci};
        VK_CHECK(vkCreateDevice(physical, &dci, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);

        const VkDescriptorSetLayoutBinding bindings[2]{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
        const VkDescriptorSetLayoutCreateInfo slci{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bindings};
        VK_CHECK(vkCreateDescriptorSetLayout(device, &slci, nullptr, &set_layout));
        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
        const VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                              nullptr, 0, 1, &set_layout, 1, &range};
        VK_CHECK(vkCreatePipelineLayout(device, &plci, nullptr, &layout));
        // NXEMU_ASTC_SPV=<file> runs another build of the shader (to compare variants)
        std::vector<uint32_t> spv(std::begin(ASTC_DECODER_COMP_SPV),
                                  std::end(ASTC_DECODER_COMP_SPV));
        if (const char* path = std::getenv("NXEMU_ASTC_SPV")) {
            if (std::FILE* f = std::fopen(path, "rb")) {
                std::fseek(f, 0, SEEK_END);
                spv.resize(static_cast<size_t>(std::ftell(f)) / 4);
                std::fseek(f, 0, SEEK_SET);
                std::fread(spv.data(), 4, spv.size(), f);
                std::fclose(f);
            }
        }
        const VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr,
                                            0, spv.size() * 4, spv.data()};
        VkShaderModule module;
        VK_CHECK(vkCreateShaderModule(device, &smci, nullptr, &module));
        const VkComputePipelineCreateInfo cpci{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            nullptr,
            0,
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
             VK_SHADER_STAGE_COMPUTE_BIT, module, "main"},
            layout};
        VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline));
        vkDestroyShaderModule(device, module, nullptr);

        const VkDescriptorPoolSize sizes[2]{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
        const VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                              nullptr,
                                              VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
                                              4, 2, sizes};
        VK_CHECK(vkCreateDescriptorPool(device, &dpci, nullptr, &pool));
        const VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                          VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
        VK_CHECK(vkCreateCommandPool(device, &cpi, nullptr, &cmd_pool));
        const VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0,
                                         VK_QUERY_TYPE_TIMESTAMP, 2};
        VK_CHECK(vkCreateQueryPool(device, &qpci, nullptr, &queries));
    }

    // Decodes a block linear ASTC texture (one GOB high blocks, block_height = 0) of
    // blocks_x * blocks_y blocks. Returns RGBA8 texels and the GPU time in microseconds.
    std::vector<uint32_t> Decode(const std::vector<AstcSpec::Block>& blocks, uint32_t blocks_x,
                                 uint32_t blocks_y, uint32_t bw, uint32_t bh, bool srgb,
                                 double* gpu_us = nullptr, int repeat = 1) {
        const uint32_t width = blocks_x * bw;
        const uint32_t height = blocks_y * bh;
        const uint32_t row_bytes = blocks_x * 16;
        const uint32_t gobs_x = (row_bytes + 63) / 64;
        const uint32_t block_size = gobs_x * 512;
        const uint32_t gob_rows = (blocks_y + 7) / 8;

        Buffer input = MakeBuffer(static_cast<VkDeviceSize>(gob_rows) * block_size,
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        std::memset(input.mapped, 0, input.size);
        for (uint32_t by = 0; by < blocks_y; ++by) {
            for (uint32_t bx = 0; bx < blocks_x; ++bx) {
                // Same block linear addressing as the shader's main()
                const uint32_t x = bx * 16;
                const uint32_t y = by;
                const uint32_t swizzle = ((x % 64) / 32) * 256 + ((y % 8) / 2) * 64 +
                                         ((x % 32) / 16) * 32 + (y % 2) * 16 + (x % 16);
                const uint32_t offset = (y >> 3) * block_size + ((x >> 6) << 9) + swizzle;
                std::memcpy(static_cast<uint8_t*>(input.mapped) + offset,
                            blocks[by * blocks_x + bx].data(), 16);
            }
        }
        Buffer output = MakeBuffer(static_cast<VkDeviceSize>(width) * height * 4,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT);

        VkImage image;
        const VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                    nullptr,
                                    0,
                                    VK_IMAGE_TYPE_2D,
                                    VK_FORMAT_R8G8B8A8_UNORM,
                                    {width, height, 1},
                                    1,
                                    1,
                                    VK_SAMPLE_COUNT_1_BIT,
                                    VK_IMAGE_TILING_OPTIMAL,
                                    VK_IMAGE_USAGE_STORAGE_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                    VK_SHARING_MODE_EXCLUSIVE};
        VK_CHECK(vkCreateImage(device, &ici, nullptr, &image));
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(device, image, &req);
        VkDeviceMemory image_memory;
        const VkMemoryAllocateInfo ai{
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size,
            FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        VK_CHECK(vkAllocateMemory(device, &ai, nullptr, &image_memory));
        VK_CHECK(vkBindImageMemory(device, image, image_memory, 0));
        VkImageView view;
        const VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                        nullptr,
                                        0,
                                        image,
                                        VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                        VK_FORMAT_R8G8B8A8_UNORM,
                                        {},
                                        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(device, &vci, nullptr, &view));

        VkDescriptorSet set;
        const VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               nullptr, pool, 1, &set_layout};
        VK_CHECK(vkAllocateDescriptorSets(device, &dsai, &set));
        const VkDescriptorBufferInfo dbi{input.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorImageInfo dii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet writes[2]{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
             VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbi},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
             VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii}};
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);

        VkCommandBuffer cmd;
        const VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                               nullptr, cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                               1};
        VK_CHECK(vkAllocateCommandBuffers(device, &cbai, &cmd));
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                             VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdResetQueryPool(cmd, queries, 0, 2);
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                     nullptr,
                                     0,
                                     VK_ACCESS_SHADER_WRITE_BIT,
                                     VK_IMAGE_LAYOUT_UNDEFINED,
                                     VK_IMAGE_LAYOUT_GENERAL,
                                     VK_QUEUE_FAMILY_IGNORED,
                                     VK_QUEUE_FAMILY_IGNORED,
                                     image,
                                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0,
                                nullptr);
        const PushConstants pc{{bw, bh}, block_size * gob_rows, block_size, 9, 0, 0,
                               srgb ? 1u : 0u};
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
        for (int r = 0; r < repeat; ++r) {
            vkCmdDispatch(cmd, (blocks_x + 7) / 8, (blocks_y + 7) / 8, 1);
        }
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
        const VkBufferImageCopy copy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
                                     {width, height, 1}};
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, output.buffer, 1,
                               &copy);
        VK_CHECK(vkEndCommandBuffer(cmd));
        const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1,
                              &cmd};
        VK_CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue));
        if (gpu_us) {
            uint64_t ts[2]{};
            VK_CHECK(vkGetQueryPoolResults(device, queries, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                           VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            *gpu_us = static_cast<double>(ts[1] - ts[0]) * timestamp_period / 1000.0;
        }

        std::vector<uint32_t> texels(static_cast<size_t>(width) * height);
        std::memcpy(texels.data(), output.mapped, texels.size() * 4);

        vkFreeCommandBuffers(device, cmd_pool, 1, &cmd);
        vkFreeDescriptorSets(device, pool, 1, &set);
        vkDestroyImageView(device, view, nullptr);
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, image_memory, nullptr);
        Free(input);
        Free(output);
        return texels;
    }
};

std::vector<uint32_t> CpuDecode(const std::vector<AstcSpec::Block>& blocks, uint32_t blocks_x,
                                uint32_t blocks_y, uint32_t bw, uint32_t bh, bool srgb) {
    std::vector<uint8_t> data(blocks.size() * 16);
    for (size_t i = 0; i < blocks.size(); ++i) {
        std::memcpy(data.data() + i * 16, blocks[i].data(), 16);
    }
    const uint32_t width = blocks_x * bw;
    const uint32_t height = blocks_y * bh;
    std::vector<uint32_t> texels(static_cast<size_t>(width) * height);
    const std::span<uint8_t> out{reinterpret_cast<uint8_t*>(texels.data()), texels.size() * 4};
#ifdef ASTC_OLD_API
    (void)srgb;
    Tegra::Texture::ASTC::Decompress(data, width, height, 1, bw, bh, out);
#else
    Tegra::Texture::ASTC::Decompress(data, width, height, 1, bw, bh, out, srgb);
#endif
    return texels;
}

int RunSpec(Gpu& gpu) {
    int failed = 0;
    int wrong_texels = 0;
    const std::vector<AstcSpec::Case> cases = AstcSpec::BuildCases();
    for (const AstcSpec::Case& c : cases) {
        const std::vector<uint32_t> got =
            gpu.Decode({c.block}, 1, 1, c.block_w, c.block_h, c.srgb);
        int wrong = 0;
        for (size_t i = 0; i < c.expected.size(); ++i) {
            if (got[i] != c.expected[i]) {
                if (wrong == 0) {
                    std::printf("FAIL %-32s texel %zu: got %08X want %08X\n", c.name.c_str(), i,
                                got[i], c.expected[i]);
                }
                ++wrong;
            }
        }
        failed += wrong != 0;
        wrong_texels += wrong;
    }
    std::printf("gpu spec: %zu cases, %d failed, %d wrong texels\n", cases.size(), failed,
                wrong_texels);
    return failed;
}

int RunFuzz(Gpu& gpu) {
    static constexpr uint32_t sizes[][2]{{4, 4},  {5, 4},  {5, 5},   {6, 5},   {6, 6},
                                         {8, 5},  {8, 6},  {8, 8},   {10, 5},  {10, 6},
                                         {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    std::mt19937_64 rng{42};
    int failed_blocks = 0;
    size_t total_blocks = 0;
    int printed = 0;
    for (const auto& size : sizes) {
        for (const bool srgb : {false, true}) {
            const uint32_t bw = size[0], bh = size[1];
            const uint32_t bx = 32, by = 32;
            std::vector<AstcSpec::Block> blocks(bx * by);
            for (auto& b : blocks) {
                const uint64_t lo = rng(), hi = rng();
                std::memcpy(b.data(), &lo, 8);
                std::memcpy(b.data() + 8, &hi, 8);
            }
            const auto gpu_texels = gpu.Decode(blocks, bx, by, bw, bh, srgb);
            const auto cpu_texels = CpuDecode(blocks, bx, by, bw, bh, srgb);
            const uint32_t width = bx * bw;
            for (uint32_t b = 0; b < bx * by; ++b) {
                const uint32_t x0 = (b % bx) * bw, y0 = (b / bx) * bh;
                bool differs = false;
                uint32_t g = 0, c = 0;
                for (uint32_t y = 0; y < bh && !differs; ++y) {
                    for (uint32_t x = 0; x < bw; ++x) {
                        g = gpu_texels[(y0 + y) * width + x0 + x];
                        c = cpu_texels[(y0 + y) * width + x0 + x];
                        if (g != c) {
                            differs = true;
                            break;
                        }
                    }
                }
                if (differs) {
                    ++failed_blocks;
                    if (std::FILE* dump = std::getenv("NXEMU_ASTC_DUMP")
                                              ? std::fopen(std::getenv("NXEMU_ASTC_DUMP"), "a")
                                              : nullptr) {
                        std::fprintf(dump, "%u %u %d ", bw, bh, srgb ? 1 : 0);
                        for (uint8_t v : blocks[b]) {
                            std::fprintf(dump, "%02x", v);
                        }
                        std::fprintf(dump, " %08X %08X\n", g, c);
                        std::fclose(dump);
                    }
                    if (printed++ < 12) {
                        std::printf("DIFF %ux%u%s block %u (mode %03X): gpu %08X cpu %08X\n", bw,
                                    bh, srgb ? " srgb" : "", b,
                                    blocks[b][0] | ((blocks[b][1] & 7) << 8), g, c);
                    }
                }
            }
            total_blocks += blocks.size();
        }
    }
    std::printf("gpu/cpu fuzz: %zu blocks, %d differ\n", total_blocks, failed_blocks);
    return failed_blocks;
}

int RunBench(Gpu& gpu) {
    // 2048x2048 texture of real looking blocks: the random LA/RGB blocks of astc_blocks.h
    const std::vector<AstcSpec::Case> cases = AstcSpec::BuildCases();
    for (const auto& size : {std::array<uint32_t, 2>{4, 4}, std::array<uint32_t, 2>{8, 8}}) {
        const uint32_t bx = 2048 / size[0], by = 2048 / size[1];
        std::vector<AstcSpec::Block> blocks(bx * by);
        for (size_t i = 0; i < blocks.size(); ++i) {
            blocks[i] = cases[i % 200].block;
        }
        std::vector<double> times;
        for (int run = 0; run < 7; ++run) {
            double us = 0;
            gpu.Decode(blocks, bx, by, size[0], size[1], false, &us, 10);
            times.push_back(us / 10);
        }
        std::sort(times.begin(), times.end());
        std::printf("bench %ux%u 2048x2048: median %.1f us per decode (min %.1f, max %.1f)\n",
                    size[0], size[1], times[3], times[0], times[6]);
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const std::string what = argc > 1 ? argv[1] : "all";
    Gpu gpu;
    gpu.Init();
    int failed = 0;
    if (what == "all" || what == "spec") {
        failed += RunSpec(gpu);
    }
    if (what == "all" || what == "fuzz") {
        failed += RunFuzz(gpu);
    }
    if (what == "one" && argc >= 6) {
        // one <32 hex digits> <block w> <block h> <srgb>: print both decodes of one block
        AstcSpec::Block block{};
        for (int i = 0; i < 16; ++i) {
            block[i] = static_cast<uint8_t>(std::stoul(std::string(argv[2] + i * 2, 2), nullptr, 16));
        }
        const uint32_t bw = std::stoul(argv[3]), bh = std::stoul(argv[4]);
        const bool srgb = std::stoul(argv[5]) != 0;
        const auto g = gpu.Decode({block}, 1, 1, bw, bh, srgb);
        const auto c = CpuDecode({block}, 1, 1, bw, bh, srgb);
        for (uint32_t y = 0; y < bh; ++y) {
            for (uint32_t x = 0; x < bw; ++x) {
                const uint32_t i = y * bw + x;
                std::printf("%s%08X/%08X", x ? " " : "", g[i], c[i]);
            }
            std::printf("\n");
        }
    }
    if (what == "bench") {
        RunBench(gpu);
    }
    return failed == 0 ? 0 : 1;
}
