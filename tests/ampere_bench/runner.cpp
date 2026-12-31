// SPDX-FileCopyrightText: Copyright 2026 nxemu Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs recorded Ampere compute programs through the shader translator and Vulkan.
// Usage: runner <case directory>...
//        runner --lower <file>
// Prints one line per case: name, tab, stage reached ("ok" or where it failed), tab, message.
//        runner --pixel <file>
//        runner --all <file>
//        runner --direct <any of the above>
// --lower only converts the programs of a file, each preceded by its size in bytes as a u32. --pixel
// translates the fragment programs among them to SPIR-V with every color output enabled; its message
// is the number of words and of 32-bit multiplications. --all translates every program to SPIR-V,
// as a fragment program when it interpolates inputs, a vertex program when it stores attributes and
// a compute program otherwise. --direct keeps the programs as Ampere code for the direct translator
// (NXEMU_AMPERE_DIRECT) instead of converting them to Maxwell code.

#define VK_NO_PROTOTYPES
#include <Windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/asserts.h"
#include "common/cityhash.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_shader_recompiler/backend/spirv/emit_spirv.h"
#include "yuzu_shader_recompiler/environment.h"
#include "yuzu_shader_recompiler/exception.h"
#include "yuzu_shader_recompiler/frontend/ampere/direct/translate.h"
#include "yuzu_shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "yuzu_shader_recompiler/frontend/ampere/program_address_map.h"
#include "yuzu_shader_recompiler/frontend/ampere/program_capture.h"
#include "yuzu_shader_recompiler/frontend/maxwell/control_flow.h"
#include "yuzu_shader_recompiler/frontend/maxwell/translate_program.h"
#include "yuzu_shader_recompiler/host_translate_info.h"
#include "yuzu_shader_recompiler/profile.h"

VideoSettings videoSettings{};

// The libraries report failed asserts to the module that links them
void assert_fail_impl(const char* file, uint32_t line, const char*, const char* message) {
    std::fprintf(stderr, "Assertion failed: %s:%u: %s\n", file, line, message);
}

[[noreturn]] void unreachable_impl(const char* file, uint32_t line, const char*, const char* message) {
    std::fprintf(stderr, "Unreachable code: %s:%u: %s\n", file, line, message);
    std::abort();
}

namespace {

using Shader::Ampere::Instruction;

constexpr u32 CBUF_SIZE = 0x10000;
constexpr u64 INPUT_ADDRESS = 0x100000000ULL;
constexpr u64 OUTPUT_ADDRESS = 0x200000000ULL;
constexpr u32 PUSH_CONSTANTS_SIZE = 128;
constexpr u32 CODE_START = 0x50;

bool g_direct = false;

#define VK_FUNCTIONS(X)                                                                            \
    X(vkEnumeratePhysicalDevices)                                                                  \
    X(vkGetPhysicalDeviceProperties2)                                                              \
    X(vkGetPhysicalDeviceFeatures2)                                                                \
    X(vkGetPhysicalDeviceMemoryProperties)                                                         \
    X(vkGetPhysicalDeviceQueueFamilyProperties)                                                    \
    X(vkEnumerateDeviceExtensionProperties)                                                        \
    X(vkCreateDevice)                                                                              \
    X(vkGetDeviceQueue)                                                                            \
    X(vkCreateBuffer)                                                                              \
    X(vkGetBufferMemoryRequirements)                                                               \
    X(vkAllocateMemory)                                                                            \
    X(vkBindBufferMemory)                                                                          \
    X(vkMapMemory)                                                                                 \
    X(vkCreateShaderModule)                                                                        \
    X(vkDestroyShaderModule)                                                                       \
    X(vkCreateDescriptorSetLayout)                                                                 \
    X(vkDestroyDescriptorSetLayout)                                                                \
    X(vkCreatePipelineLayout)                                                                      \
    X(vkDestroyPipelineLayout)                                                                     \
    X(vkCreateComputePipelines)                                                                    \
    X(vkDestroyPipeline)                                                                           \
    X(vkCreateDescriptorPool)                                                                      \
    X(vkDestroyDescriptorPool)                                                                     \
    X(vkAllocateDescriptorSets)                                                                    \
    X(vkUpdateDescriptorSets)                                                                      \
    X(vkCreateCommandPool)                                                                         \
    X(vkAllocateCommandBuffers)                                                                    \
    X(vkBeginCommandBuffer)                                                                        \
    X(vkEndCommandBuffer)                                                                          \
    X(vkCmdBindPipeline)                                                                           \
    X(vkCmdBindDescriptorSets)                                                                     \
    X(vkCmdPushConstants)                                                                          \
    X(vkCmdDispatch)                                                                               \
    X(vkCmdPipelineBarrier)                                                                        \
    X(vkQueueSubmit)                                                                               \
    X(vkCreateFence)                                                                               \
    X(vkWaitForFences)                                                                             \
    X(vkResetFences)
PFN_vkCreateInstance vkCreateInstance{};
#define DECLARE(name) PFN_##name name{};
VK_FUNCTIONS(DECLARE)
#undef DECLARE

struct StageError : std::runtime_error {
    StageError(std::string stage_, const std::string& message)
        : std::runtime_error{message}, stage{std::move(stage_)} {}
    std::string stage;
};

void Check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) {
        throw StageError{"vulkan", std::string{what} + " returned " + std::to_string(result)};
    }
}

std::vector<u8> ReadFile(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, {}};
}

struct Case {
    std::vector<Instruction> code;
    std::vector<u64> maxwell;
    std::map<u32, std::vector<u8>> cbufs;
    std::vector<u8> input;
    std::map<std::string, u32> values;
    bool fragment{};
    bool vertex{};
    bool ampere{};
    u32 texture_buffer{};

    u32 Value(const std::string& key) const {
        const auto it = values.find(key);
        return it == values.end() ? 0 : it->second;
    }
};

Case LoadCase(const std::filesystem::path& directory) {
    Case test;
    const std::vector<u8> code{ReadFile(directory / "code.bin")};
    test.code.resize(code.size() / sizeof(Instruction));
    std::memcpy(test.code.data(), code.data(), test.code.size() * sizeof(Instruction));
    test.input = ReadFile(directory / "in.bin");
    std::ifstream values{directory / "case.txt"};
    std::string key;
    for (u32 value; values >> key >> value;) {
        test.values[key] = value;
    }
    for (u32 index = 0; index < 18; ++index) {
        const std::filesystem::path path{directory / ("cb" + std::to_string(index) + ".bin")};
        if (std::filesystem::exists(path)) {
            test.cbufs[index] = ReadFile(path);
        }
    }
    u8* const params = test.cbufs[0].data() + test.Value("params");
    std::memcpy(params, &INPUT_ADDRESS, sizeof(u64));
    std::memcpy(params + sizeof(u64), &OUTPUT_ADDRESS, sizeof(u64));
    return test;
}

class BenchEnvironment final : public Shader::Environment {
public:
    explicit BenchEnvironment(const Case& test_) : test{test_} {
        stage = Shader::Stage::Compute;
        start_address = CODE_START;
        if (test.fragment) {
            stage = Shader::Stage::Fragment;
            sph.ps.omap.target = ~0U;
        } else if (test.vertex) {
            stage = Shader::Stage::VertexB;
        }
    }

    bool IsAmpereCode() const override {
        return test.ampere;
    }

    u64 ReadInstruction(u32 address) override {
        if (address / 8 >= test.maxwell.size()) {
            throw Shader::RuntimeError("Read past the end of the program at 0x{:x}", address);
        }
        return test.maxwell[address / 8];
    }
    u32 TranslateProgramAddress(u32 address) const override {
        return Shader::Ampere::NativeProgramAddress(test.maxwell, address).value_or(address);
    }
    bool IsNativeProgram() const override {
        return true;
    }
    u32 ReadCbufValue(u32 index, u32 offset) override {
        u32 value{};
        const auto it = test.cbufs.find(index);
        if (it != test.cbufs.end() && offset + sizeof(value) <= it->second.size()) {
            std::memcpy(&value, it->second.data() + offset, sizeof(value));
        }
        return value;
    }
    u32 ReadCbufSize(u32 index) override {
        return test.cbufs.contains(index) ? CBUF_SIZE : 0;
    }
    bool IsCbufStorageBufferPointer(u32 index, u32 offset) override {
        const u64 pointer =
            ReadCbufValue(index, offset) | (u64{ReadCbufValue(index, offset + 4)} << 32);
        return pointer == INPUT_ADDRESS || pointer == OUTPUT_ADDRESS;
    }
    bool IsCbufIndirectStorageBufferPointer(u32, u32, u32) override {
        return false;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    std::optional<Shader::TexturePoolInfo> ReadTexturePoolInfo() override {
        return Shader::TexturePoolInfo{4095, 4095};
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return test.texture_buffer;
    }
    u32 LocalMemorySize() const override {
        return test.Value("local");
    }
    u32 SharedMemorySize() const override {
        if (const char* shared = std::getenv("RUNNER_SHARED")) {
            return static_cast<u32>(std::strtoul(shared, nullptr, 0)); // game programs from --all
        }
        return test.Value("shared");
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {test.Value("group"), 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    const Case& test;
};

struct Buffer {
    VkBuffer handle{};
    u8* data{};
    VkDeviceSize size{};
};

class Gpu {
public:
    Gpu() {
        const HMODULE library = LoadLibraryW(L"vulkan-1.dll");
        const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            GetProcAddress(library, "vkGetInstanceProcAddr"));
        vkCreateInstance =
            reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
        const VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                    .apiVersion = VK_API_VERSION_1_3};
        const VkInstanceCreateInfo instance_ci{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                               .pApplicationInfo = &app};
        Check(vkCreateInstance(&instance_ci, nullptr, &instance), "vkCreateInstance");
#define LOAD(name) name = reinterpret_cast<PFN_##name>(get(instance, #name));
        VK_FUNCTIONS(LOAD)
#undef LOAD
        PickDevice();
        CreateDevice();
        input = CreateBuffer(1 << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        output = CreateBuffer(1 << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        for (Buffer& cbuf : cbufs) {
            cbuf = CreateBuffer(CBUF_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        }
    }

    // The same choices PipelineCache makes for NVIDIA's driver
    Shader::Profile MakeProfile() const {
        Shader::Profile profile{};
        profile.supported_spirv = 0x00010600U;
        profile.support_descriptor_aliasing = true;
        profile.support_int8 = true;
        profile.support_int16 = true;
        profile.support_storage_buffer_8bit = true;
        profile.support_storage_buffer_16bit = true;
        profile.support_int64 = true;
        profile.support_float_controls = true;
        profile.support_separate_denorm_behavior =
            controls.denormBehaviorIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL;
        profile.support_separate_rounding_mode =
            controls.roundingModeIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL;
        profile.support_fp16_denorm_preserve = controls.shaderDenormPreserveFloat16 != VK_FALSE;
        profile.support_fp32_denorm_preserve = controls.shaderDenormPreserveFloat32 != VK_FALSE;
        profile.support_fp16_denorm_flush = controls.shaderDenormFlushToZeroFloat16 != VK_FALSE;
        profile.support_fp32_denorm_flush = controls.shaderDenormFlushToZeroFloat32 != VK_FALSE;
        profile.support_fp16_signed_zero_nan_preserve =
            controls.shaderSignedZeroInfNanPreserveFloat16 != VK_FALSE;
        profile.support_fp32_signed_zero_nan_preserve =
            controls.shaderSignedZeroInfNanPreserveFloat32 != VK_FALSE;
        profile.support_fp64_signed_zero_nan_preserve =
            controls.shaderSignedZeroInfNanPreserveFloat64 != VK_FALSE;
        profile.support_explicit_workgroup_layout = explicit_layout;
        profile.support_vote = true;
        profile.support_sampled_image_array_nonuniform_indexing = true;
        profile.support_typeless_image_loads = true;
        profile.support_demote_to_helper_invocation = true;
        profile.support_int64_atomics = true;
        profile.support_float32_atomic_add = float_atomics;
        profile.support_derivative_control = true;
        profile.has_broken_fp16_float_controls = true;
        profile.max_subgroup_size = subgroup_size;
        profile.min_ssbo_alignment = ssbo_alignment;
        return profile;
    }

    Shader::HostTranslateInfo MakeHostInfo() const {
        Shader::HostTranslateInfo info{};
        info.support_float64 = true;
        info.support_float16 = true;
        info.support_int64 = true;
        info.support_pointer_windows = true;
        info.support_snorm_render_buffer = true;
        info.min_ssbo_alignment = ssbo_alignment;
        info.support_conditional_barrier = true;
        info.max_bindless_descriptors_per_stage = 1 << 20;
        info.max_storage_images_per_stage = 1024;
        info.support_null_descriptor = true;
        info.support_separate_sampler = true;
        info.support_compute_direct_textures = true;
        return info;
    }

    std::vector<u8> Run(const Case& test, const Shader::Info& info, std::span<const u32> spirv) {
        std::memcpy(input.data, test.input.data(), test.input.size());
        std::memset(output.data, 0xCD, output.size);

        std::vector<VkDescriptorSetLayoutBinding> bindings;
        std::vector<VkDescriptorBufferInfo> buffers;
        const auto add = [&](VkDescriptorType type, const Buffer& buffer) {
            bindings.push_back({static_cast<u32>(bindings.size()), type, 1,
                                VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            buffers.push_back({buffer.handle, 0, buffer.size});
        };
        for (const auto& desc : info.constant_buffer_descriptors) {
            std::memset(cbufs[desc.index].data, 0, CBUF_SIZE);
            if (const auto it = test.cbufs.find(desc.index); it != test.cbufs.end()) {
                std::memcpy(cbufs[desc.index].data, it->second.data(), it->second.size());
            }
            add(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, cbufs[desc.index]);
        }
        for (const auto& desc : info.storage_buffers_descriptors) {
            u64 pointer{};
            const auto it = test.cbufs.find(desc.cbuf_index);
            if (it != test.cbufs.end() &&
                desc.cbuf_offset + sizeof(pointer) <= it->second.size()) {
                std::memcpy(&pointer, it->second.data() + desc.cbuf_offset, sizeof(pointer));
            }
            if (pointer != INPUT_ADDRESS && pointer != OUTPUT_ADDRESS) {
                throw StageError{"bind", "storage buffer pointer at c" +
                                             std::to_string(desc.cbuf_index) + "[" +
                                             std::to_string(desc.cbuf_offset) +
                                             "] is not a test buffer"};
            }
            add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, pointer == INPUT_ADDRESS ? input : output);
        }
        if (!info.texture_descriptors.empty() || !info.image_descriptors.empty()) {
            throw StageError{"bind", "program uses textures"};
        }

        const VkShaderModuleCreateInfo module_ci{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = spirv.size_bytes(),
            .pCode = spirv.data(),
        };
        VkShaderModule module;
        Check(vkCreateShaderModule(device, &module_ci, nullptr, &module), "vkCreateShaderModule");
        const VkDescriptorSetLayoutCreateInfo set_ci{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        VkDescriptorSetLayout set_layout;
        Check(vkCreateDescriptorSetLayout(device, &set_ci, nullptr, &set_layout),
              "vkCreateDescriptorSetLayout");
        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, PUSH_CONSTANTS_SIZE};
        const VkPipelineLayoutCreateInfo layout_ci{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1,
            .pSetLayouts = &set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        };
        VkPipelineLayout layout;
        Check(vkCreatePipelineLayout(device, &layout_ci, nullptr, &layout),
              "vkCreatePipelineLayout");
        const VkComputePipelineCreateInfo pipeline_ci{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage =
                {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = module,
                    .pName = "main",
                },
            .layout = layout,
        };
        VkPipeline pipeline;
        Check(vkCreateComputePipelines(device, nullptr, 1, &pipeline_ci, nullptr, &pipeline),
              "vkCreateComputePipelines");

        const std::array<VkDescriptorPoolSize, 2> sizes{{
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32},
        }};
        const VkDescriptorPoolCreateInfo pool_ci{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1,
            .poolSizeCount = static_cast<u32>(sizes.size()),
            .pPoolSizes = sizes.data(),
        };
        VkDescriptorPool pool;
        Check(vkCreateDescriptorPool(device, &pool_ci, nullptr, &pool), "vkCreateDescriptorPool");
        const VkDescriptorSetAllocateInfo set_ai{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &set_layout,
        };
        VkDescriptorSet set;
        Check(vkAllocateDescriptorSets(device, &set_ai, &set), "vkAllocateDescriptorSets");
        std::vector<VkWriteDescriptorSet> writes;
        for (u32 i = 0; i < bindings.size(); ++i) {
            writes.push_back({
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set,
                .dstBinding = i,
                .descriptorCount = 1,
                .descriptorType = bindings[i].descriptorType,
                .pBufferInfo = &buffers[i],
            });
        }
        vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);

        const VkCommandBufferBeginInfo begin{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        Check(vkBeginCommandBuffer(commands, &begin), "vkBeginCommandBuffer");
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0,
                                nullptr);
        const std::array<u32, PUSH_CONSTANTS_SIZE / sizeof(u32)> push{};
        vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, PUSH_CONSTANTS_SIZE,
                           push.data());
        vkCmdDispatch(commands, test.Value("groups"), 1, 1);
        const VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        Check(vkEndCommandBuffer(commands), "vkEndCommandBuffer");
        const VkSubmitInfo submit{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &commands,
        };
        constexpr u64 TIMEOUT_NS = 10'000'000'000ULL;
        Check(vkQueueSubmit(queue, 1, &submit, fence), "vkQueueSubmit");
        Check(vkWaitForFences(device, 1, &fence, VK_TRUE, TIMEOUT_NS), "vkWaitForFences");
        Check(vkResetFences(device, 1, &fence), "vkResetFences");

        vkDestroyDescriptorPool(device, pool, nullptr);
        vkDestroyPipeline(device, pipeline, nullptr);
        vkDestroyPipelineLayout(device, layout, nullptr);
        vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
        vkDestroyShaderModule(device, module, nullptr);
        return {output.data, output.data + test.Value("out_size")};
    }

private:
    void PickDevice() {
        u32 count{};
        Check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "vkEnumeratePhysicalDevices");
        std::vector<VkPhysicalDevice> devices(count);
        Check(vkEnumeratePhysicalDevices(instance, &count, devices.data()),
              "vkEnumeratePhysicalDevices");
        for (const VkPhysicalDevice candidate : devices) {
            VkPhysicalDeviceVulkan11Properties vulkan11{
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
            controls = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES,
                        .pNext = &vulkan11};
            VkPhysicalDeviceProperties2 properties{
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &controls};
            vkGetPhysicalDeviceProperties2(candidate, &properties);
            constexpr u32 NVIDIA = 0x10DE;
            if (properties.properties.vendorID == NVIDIA) {
                physical = candidate;
                subgroup_size = vulkan11.subgroupSize;
                ssbo_alignment = static_cast<u32>(
                    properties.properties.limits.minStorageBufferOffsetAlignment);
                return;
            }
        }
        throw std::runtime_error{"no NVIDIA card"};
    }

    void CreateDevice() {
        u32 count{};
        vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> available(count);
        vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, available.data());
        std::vector<const char*> extensions;
        const auto enable = [&](const char* name) {
            for (const VkExtensionProperties& extension : available) {
                if (std::strcmp(extension.extensionName, name) == 0) {
                    extensions.push_back(name);
                    return true;
                }
            }
            return false;
        };
        VkPhysicalDeviceShaderAtomicFloatFeaturesEXT atomic_float{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT};
        VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR layout{
            .sType =
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR,
            .pNext = &atomic_float};
        VkPhysicalDeviceVulkan13Features vulkan13{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &layout};
        VkPhysicalDeviceVulkan12Features vulkan12{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &vulkan13};
        VkPhysicalDeviceVulkan11Features vulkan11{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &vulkan12};
        VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                           .pNext = &vulkan11};
        explicit_layout = enable(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
        float_atomics = enable(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME);
        vkGetPhysicalDeviceFeatures2(physical, &features);
        explicit_layout &= layout.workgroupMemoryExplicitLayout != VK_FALSE;
        float_atomics &= atomic_float.shaderBufferFloat32AtomicAdd != VK_FALSE;

        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        u32 family{};
        while ((families[family].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0) {
            ++family;
        }
        const float priority = 0.0f;
        const VkDeviceQueueCreateInfo queue_ci{
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family,
            .queueCount = 1,
            .pQueuePriorities = &priority,
        };
        const VkDeviceCreateInfo device_ci{
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .pNext = &features,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queue_ci,
            .enabledExtensionCount = static_cast<u32>(extensions.size()),
            .ppEnabledExtensionNames = extensions.data(),
        };
        Check(vkCreateDevice(physical, &device_ci, nullptr, &device), "vkCreateDevice");
        vkGetDeviceQueue(device, family, 0, &queue);
        const VkCommandPoolCreateInfo pool_ci{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = family,
        };
        VkCommandPool pool;
        Check(vkCreateCommandPool(device, &pool_ci, nullptr, &pool), "vkCreateCommandPool");
        const VkCommandBufferAllocateInfo commands_ai{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        Check(vkAllocateCommandBuffers(device, &commands_ai, &commands),
              "vkAllocateCommandBuffers");
        const VkFenceCreateInfo fence_ci{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        Check(vkCreateFence(device, &fence_ci, nullptr, &fence), "vkCreateFence");
    }

    Buffer CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage) {
        Buffer buffer{.size = size};
        const VkBufferCreateInfo buffer_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
        Check(vkCreateBuffer(device, &buffer_ci, nullptr, &buffer.handle), "vkCreateBuffer");
        VkMemoryRequirements requirements;
        vkGetBufferMemoryRequirements(device, buffer.handle, &requirements);
        VkPhysicalDeviceMemoryProperties memory;
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        constexpr VkMemoryPropertyFlags WANTED =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        u32 type{};
        while ((requirements.memoryTypeBits & (1U << type)) == 0 ||
               (memory.memoryTypes[type].propertyFlags & WANTED) != WANTED) {
            ++type;
        }
        const VkMemoryAllocateInfo memory_ai{
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = requirements.size,
            .memoryTypeIndex = type,
        };
        VkDeviceMemory allocation;
        Check(vkAllocateMemory(device, &memory_ai, nullptr, &allocation), "vkAllocateMemory");
        Check(vkBindBufferMemory(device, buffer.handle, allocation, 0), "vkBindBufferMemory");
        Check(vkMapMemory(device, allocation, 0, VK_WHOLE_SIZE, 0,
                          reinterpret_cast<void**>(&buffer.data)),
              "vkMapMemory");
        return buffer;
    }

    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkCommandBuffer commands{};
    VkFence fence{};
    VkPhysicalDeviceFloatControlsProperties controls{};
    u32 subgroup_size{};
    u32 ssbo_alignment{};
    bool explicit_layout{};
    bool float_atomics{};
    Buffer input;
    Buffer output;
    std::array<Buffer, 18> cbufs;
};

// Converts the program the way VideoCommon::LoadNativeProgram does
void Lower(Case& test) {
    using Result = Shader::Ampere::ProgramCaptureState::Result;
    Shader::Ampere::ProgramCaptureState capture;
    std::vector<Instruction> code;
    for (u32 index = 0; index < test.code.size(); ++index) {
        code.push_back(test.code[index]);
        const Result result = capture.Observe(code.back(), index);
        if (result == Result::InvalidTarget) {
            throw StageError{"lower", "branch out of bounds"};
        }
        if (result == Result::Complete) {
            break;
        }
    }
    if (g_direct) {
        Shader::ProgramHeader header{};
        Shader::Stage stage = Shader::Stage::Compute;
        if (test.fragment) {
            header.ps.omap.target = ~0U;
            stage = Shader::Stage::Fragment;
        } else if (test.vertex) {
            stage = Shader::Stage::VertexB;
        }
        try {
            Shader::Ampere::CheckTranslatable(code, stage, header);
        } catch (const Shader::Exception& exception) {
            throw StageError{"direct", exception.what()};
        }
        test.ampere = true;
        test.texture_buffer = 0;
        test.maxwell.assign(CODE_START / sizeof(u64), 0);
        std::memcpy(test.maxwell.data(), &header, sizeof(header));
        for (const Instruction& instruction : code) {
            test.maxwell.push_back(instruction.words[0] | (u64{instruction.words[1]} << 32));
            test.maxwell.push_back(instruction.words[2] | (u64{instruction.words[3]} << 32));
        }
        return;
    }
    const Shader::Ampere::LoweredProgram lowered =
        Shader::Ampere::LowerToMaxwell(code, {.tensor = true});
    if (!lowered) {
        const size_t index = lowered.error_offset / sizeof(Instruction);
        const std::array<u32, 4> words =
            index < code.size() ? code[index].words : std::array<u32, 4>{};
        char text[256];
        std::snprintf(text, sizeof(text), "at 0x%x: %.*s [op %03x, %08x %08x %08x %08x]",
                      lowered.error_offset, static_cast<int>(lowered.error.size()),
                      lowered.error.data(), words[0] & 0xFFF, words[0], words[1], words[2],
                      words[3]);
        throw StageError{"lower", text};
    }
    test.texture_buffer =
        lowered.required_texture_buffer == ~0U ? 0 : lowered.required_texture_buffer;
    test.maxwell.assign(CODE_START / sizeof(u64), 0);
    for (const u64 instruction : lowered.instructions) {
        if ((test.maxwell.size() * sizeof(u64)) % 32 == 0) {
            test.maxwell.push_back(0);
        }
        test.maxwell.push_back(instruction);
    }
    test.maxwell.push_back(0);
    Shader::Ampere::AppendNativeAddressMap(test.maxwell, lowered.source_instruction_offsets);
}

void WriteFile(const std::filesystem::path& path, const void* data, size_t size) {
    std::ofstream{path, std::ios::binary}.write(static_cast<const char*>(data), size);
}

std::vector<u32> Translate(const Case& test, const Shader::Profile& profile,
                           const Shader::HostTranslateInfo& host_info, Shader::Info& info) {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
    BenchEnvironment environment{test};
    try {
        Shader::Maxwell::Flow::CFG cfg{environment, flow_pool, CODE_START};
        Shader::IR::Program program{Shader::Maxwell::TranslateProgram(
            inst_pool, block_pool, environment, cfg, host_info)};
        std::vector<u32> spirv{Shader::Backend::SPIRV::EmitSPIRV(profile, program)};
        info = program.info;
        return spirv;
    } catch (const Shader::Exception& exception) {
        throw StageError{"translate", exception.what()};
    }
}

void RunCase(Gpu& gpu, const std::filesystem::path& directory) {
    Case test{LoadCase(directory)};
    Lower(test);
    Shader::Info info;
    const std::vector<u32> spirv{Translate(test, gpu.MakeProfile(), gpu.MakeHostInfo(), info)};
    WriteFile(directory / "translated.spv", spirv.data(), spirv.size() * sizeof(u32));
    const std::vector<u8> result{gpu.Run(test, info, spirv)};
    WriteFile(directory / "translated.bin", result.data(), result.size());
}

template <typename Func>
int ForEachProgram(const std::filesystem::path& path, Func&& func) {
    const std::vector<u8> data{ReadFile(path)};
    u32 number{};
    for (size_t offset = 0; offset + sizeof(u32) <= data.size(); ++number) {
        u32 size;
        std::memcpy(&size, data.data() + offset, sizeof(size));
        offset += sizeof(size);
        Case test;
        test.code.resize(size / sizeof(Instruction));
        std::memcpy(test.code.data(), data.data() + offset, size);
        offset += size;
        if (std::getenv("RUNNER_HASH")) { // the CityHash64 of each program, to match programs between files
            std::printf("%u\thash\t%016llx %u\n", number,
                        static_cast<unsigned long long>(Common::CityHash64(reinterpret_cast<const char*>(test.code.data()), size)), size);
        }
        try {
            func(test, number);
        } catch (const StageError& error) {
            const std::string message{error.what()}; // some carry the whole program after it
            std::printf("%u\t%s\t%s\n", number, error.stage.c_str(),
                        message.substr(0, message.find('\n')).c_str());
        } catch (const std::exception& error) {
            std::printf("%u\tcrash\t%s\n", number, error.what());
        }
    }
    return 0;
}

int LowerFile(const std::filesystem::path& path) {
    return ForEachProgram(path, [](Case& test, u32 number) {
        Lower(test);
        std::printf("%u\tok\t\n", number);
    });
}

int TranslatePixelFile(const std::filesystem::path& path) {
    const Gpu gpu;
    const Shader::Profile profile{gpu.MakeProfile()};
    const Shader::HostTranslateInfo host_info{gpu.MakeHostInfo()};
    return ForEachProgram(path, [&](Case& test, u32 number) {
        constexpr u32 IPA = 0x326;
        test.fragment = std::ranges::any_of(test.code, [](const Instruction& instruction) {
            return instruction.Bits(0, 12) == IPA;
        });
        if (!test.fragment) {
            return;
        }
        Lower(test);
        Shader::Info info;
        const std::vector<u32> spirv{Translate(test, profile, host_info, info)};
        constexpr size_t HEADER_WORDS = 5;
        constexpr u32 OP_F_MUL = 133;
        u32 multiplications{};
        for (size_t word = HEADER_WORDS; word < spirv.size(); word += spirv[word] >> 16) {
            multiplications += (spirv[word] & 0xFFFF) == OP_F_MUL;
        }
        std::printf("%u\tok\t%zu %u\n", number, spirv.size(), multiplications);
    });
}

int TranslateAllFile(const std::filesystem::path& path) {
    const Gpu gpu;
    const Shader::Profile profile{gpu.MakeProfile()};
    const Shader::HostTranslateInfo host_info{gpu.MakeHostInfo()};
    return ForEachProgram(path, [&](Case& test, u32 number) {
        const auto has = [&](u32 opcode) {
            return std::ranges::any_of(test.code, [opcode](const Instruction& instruction) {
                return instruction.Bits(0, 12) == opcode;
            });
        };
        test.fragment = has(0x326);
        test.vertex = !test.fragment && has(0x322);
        Lower(test);
        Shader::Info info;
        const std::vector<u32> spirv{Translate(test, profile, host_info, info)};
        std::printf("%u\tok\t%zu\n", number, spirv.size());
        if (const char* dump = std::getenv("RUNNER_DUMP"); dump && std::strtoul(dump, nullptr, 0) == number) {
            WriteFile("dump.spv", spirv.data(), spirv.size() * sizeof(u32));
        }
        if (const char* directory = std::getenv("RUNNER_DUMP_ALL")) {
            WriteFile(std::filesystem::path{directory} / (std::to_string(number) + ".spv"), spirv.data(),
                      spirv.size() * sizeof(u32));
        }
    });
}

} // Anonymous namespace

int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc >= 2 && std::strcmp(argv[1], "--direct") == 0) {
        g_direct = true;
        --argc;
        ++argv;
    }
    if (argc == 3 && std::strcmp(argv[1], "--all") == 0) {
        try {
            return TranslateAllFile(argv[2]);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
            return 1;
        }
    }
    if (argc == 3 && std::strcmp(argv[1], "--lower") == 0) {
        return LowerFile(argv[2]);
    }
    try {
        if (argc == 3 && std::strcmp(argv[1], "--pixel") == 0) {
            return TranslatePixelFile(argv[2]);
        }
        Gpu gpu;
        for (int i = 1; i < argc; ++i) {
            const std::filesystem::path directory{argv[i]};
            std::printf("%s\t", directory.filename().string().c_str());
            std::fflush(stdout);
            try {
                RunCase(gpu, directory);
                std::printf("ok\t\n");
            } catch (const StageError& error) {
                std::printf("%s\t%s\n", error.stage.c_str(), error.what());
                if (error.stage == "vulkan") {
                    return 2;
                }
            }
            std::fflush(stdout);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
