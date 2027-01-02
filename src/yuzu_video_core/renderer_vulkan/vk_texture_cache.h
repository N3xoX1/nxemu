// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/ir/transfer_command.h"

#include <compare>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "yuzu_video_core/texture_cache/texture_cache_base.h"

#include "yuzu_shader_recompiler/shader_info.h"
#include "yuzu_video_core/renderer_vulkan/vk_bindless_heap.h"
#include "yuzu_video_core/renderer_vulkan/vk_compute_pass.h"
#include "yuzu_video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "yuzu_video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "yuzu_video_core/renderer_vulkan/vk_tile_memory.h"
#include "yuzu_video_core/texture_cache/image_view_base.h"
#include "yuzu_video_core/vulkan_common/vulkan_memory_allocator.h"
#include "yuzu_video_core/vulkan_common/vulkan_wrapper.h"

namespace Settings {
struct ResolutionScalingInfo;
}

namespace Vulkan {

using Common::SlotVector;
using VideoCommon::ImageId;
using VideoCommon::NUM_RT;
using VideoCommon::Region2D;
using VideoCommon::RenderTargets;
using VideoCore::Surface::PixelFormat;

class BlitImageHelper;
class DescriptorPool;
class Device;
class Image;
class ImageView;
class Framebuffer;
class RenderPassCache;
class StagingBufferPool;
class Scheduler;

class TextureCacheRuntime : public VideoCommon::HostRuntimeCore<HostRuntimeTraits> {
public:
    explicit TextureCacheRuntime(const Device& device_, Scheduler& scheduler_,
                                 MemoryAllocator& memory_allocator_,
                                 StagingBufferPool& staging_buffer_pool_,
                                 BlitImageHelper& blit_image_helper_,
                                 RenderPassCache& render_pass_cache_,
                                 DescriptorPool& descriptor_pool,
                                 ComputePassDescriptorQueue& compute_pass_descriptor_queue);

    /// The global set of bindless pipelines, or null when sampled textures use per-draw descriptors
    [[nodiscard]] BindlessHeap* Bindless() const noexcept {
        return bindless_heap.get();
    }

    /// In device memory: large clears would otherwise read all their zeros over the bus
    [[nodiscard]] StagingBufferRef ZeroStagingBuffer(size_t size);

    void ReleaseBindlessView(VideoCommon::ImageViewId id, bool immediate) {
        if (bindless_heap) {
            bindless_heap->ReleaseImageView(id.index, immediate);
        }
    }

    /// What CurrentTick() reads, for a caller checking it on every draw
    const std::atomic<uint64_t>* ReadbackTickSource() const;

    void TickFrame();

    uint64_t GetDeviceLocalMemory() const;

    uint64_t GetDeviceMemoryUsage() const;

    /// RAM the system lacks, when the images are in it too
    uint64_t SystemMemoryShortage() const;

    bool CanReportMemoryUsage() const;

    void BlitImage(Framebuffer* dst_framebuffer, ImageView& dst, ImageView& src,
                   const Region2D& dst_region, const Region2D& src_region,
                   VideoCommon::IR::BlitFilter filter,
                   VideoCommon::IR::BlitOperation operation);

    void CopyImage(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);

    void CopyImageMSAA(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);

    /// Copies a 1x depth image into an MSAA depth image of the same guest memory. Each sample
    /// takes the 1x pixel at its place in the sample grid. Returns false when it can't.
    bool CopyDepthToMSAAAlias(Image& dst, Image& src);

    bool ShouldReinterpret(Image& dst, Image& src);

    void ReinterpretImage(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);

    /// True when alias copies of freshly cleared images must go through a buffer (NVIDIA)
    bool NeedsAliasCopyThroughBuffer() const noexcept;

    /// Copies through a scratch buffer instead of an image-to-image copy.
    /// Returns false when the images can't take this path.
    bool CopyImageThroughBuffer(Image& dst, Image& src,
                                std::span<const VideoCommon::ImageCopy> copies);

    void ConvertImage(Framebuffer* dst, ImageView& dst_view, ImageView& src_view);

    /// Gets the memory that an accelerated upload of this image needs. False if there is none
    bool CanAccelerateImageUpload(const Image& image);

    bool CanUploadMSAA(const Image& image) const noexcept;

    [[nodiscard]] VkImage AcquireMsaaScratchImage(const VkImageCreateInfo& image_ci);

    void ReleaseMsaaScratchImage(VkImage image);

    struct TirColorScratch {
        vk::Image image;
        vk::ImageView view;
        VkFormat format{};
        VkExtent2D extent{};
        uint32_t layers{};
        VkSampleCountFlagBits samples{};
    };

    /// Multisampled stand-in for a 1x color target drawn with a TIR depth buffer. Framebuffers
    /// load the target into it before they draw. It lives as long as the target.
    [[nodiscard]] const TirColorScratch& GetOrCreateTirColorScratch(VkImage color_image,
                                                                    VkFormat format,
                                                                    VkExtent2D extent,
                                                                    uint32_t layers,
                                                                    VkSampleCountFlagBits samples);

    void ReleaseTirColorScratch(VkImage color_image);

    void AccelerateImageUpload(Image&, const StagingBufferRef&,
                               std::span<const VideoCommon::SwizzleParameters>);

    void InsertUploadMemoryBarrier() {}

    void TransitionImageLayout(Image& image);

    uint32_t MaxImageDimension() const noexcept {
        return device.GetMaxImageDimension2D();
    }

    bool HasBrokenTextureViewFormats() const noexcept {
        // No known Vulkan driver has broken image views
        return false;
    }

    bool HasNativeBgr() const noexcept {
        // All known Vulkan drivers can natively handle BGR textures
        return true;
    }

    [[nodiscard]] VkBuffer GetTemporaryBuffer(size_t needed_size);

    [[nodiscard]] bool LimitsViewFormats() const noexcept
    {
        return limits_view_formats;
    }

    [[nodiscard]] std::span<const VkFormat> ViewFormats(const VideoCommon::ImageInfo & info) const;

    [[nodiscard]] bool HasLimitedViewFormats(const VideoCommon::ImageInfo & info) const;

    [[nodiscard]] bool CanView(const VideoCommon::ImageInfo & info, VkFormat view_format) const;
    [[nodiscard]] bool CanView(const VideoCommon::ImageInfo & info, PixelFormat view_format) const;

    const Device& device;
    MemoryAllocator& memory_allocator;
    BlitImageHelper& blit_image_helper;
    RenderPassCache& render_pass_cache;
    std::optional<ASTCDecoderPass> astc_decoder_pass;
    std::optional<BcEncoderPass> bc_encoder_pass;
    std::optional<BlockLinearUnswizzle2DBufferPass> bl2d_buffer_unswizzle_pass;
    std::optional<DepthStencilPackPass> depth_stencil_pack_pass;
    std::unique_ptr<MSAACopyPass> msaa_copy_pass;
    std::unique_ptr<BindlessHeap> bindless_heap;
    const Settings::ResolutionScalingInfo& resolution;
    std::array<std::vector<VkFormat>, VideoCore::Surface::MaxPixelFormat> view_formats;
    std::array<std::vector<VkFormat>, VideoCore::Surface::MaxPixelFormat> compressed_view_formats;
    bool limits_view_formats{};

    struct MsaaScratchKey {
        VkFormat format{};
        VkImageType type{};
        uint32_t width{};
        uint32_t height{};
        uint32_t depth{};
        uint32_t levels{};
        uint32_t layers{};
        VkImageUsageFlags usage{};
        VkImageCreateFlags flags{};

        std::strong_ordering operator<=>(const MsaaScratchKey&) const = default;
    };

    struct MsaaScratchImage {
        MsaaScratchKey key;
        vk::Image image;
        uint64_t tick{};
        uint32_t unused_frames{};
    };

    std::vector<MsaaScratchImage> msaa_scratch_images;

    /// Decodes an ASTC texture into a temporary RGBA8 image, compresses it to BC1, BC3 or BC7 and
    /// copies the blocks into the image, all on the GPU
    void TranscodeAstcToBcn(Image& image, const StagingBufferRef& map,
                            std::span<const VideoCommon::SwizzleParameters> swizzles);

    /// Temporary image and buffer of TranscodeAstcToBcn. The next texture of the same size uses
    /// them again at once: barriers order the two on the GPU
    struct AstcScratch {
        uint32_t width;
        uint32_t height;
        uint32_t levels;
        uint32_t layers;
        uint64_t blocks_size;
        uint64_t size;                    ///< Bytes of the texels and the blocks
        vk::Image image;                  ///< The decoded texture, RGBA8
        std::vector<vk::ImageView> views; ///< One storage view for each level
        vk::Buffer blocks;                ///< The BC blocks of every level
        uint64_t counted_bytes;           ///< Size of both in the memory usage of the device
        bool is_initialized;
        uint64_t tick;
        uint32_t unused_frames;
    };

    /// Finds or creates the temporary memory for this image. Null if there is no memory for it
    AstcScratch* AcquireAstcScratch(const Image& image);

    /// Frees the temporary memory that the GPU has finished with
    void ReleaseAstcScratches();

    /// Tells the allocator the size of all temporary memory, which the garbage collectors leave out
    void CountAstcScratches();

    std::vector<AstcScratch> astc_scratches;

    struct DimensionsStorage {
        vk::Image image;
        vk::ImageView view;
        uint64_t bytes{};
    };
    // Only the owning views retain storage, including views awaiting GPU retirement.
    std::unordered_map<uint64_t, std::weak_ptr<DimensionsStorage>> dimensions_by_extent;

    [[nodiscard]] uint64_t DimensionsMemoryUsage() const {
        uint64_t bytes{};
        for (const auto& [extent, weak] : dimensions_by_extent) {
            if (const std::shared_ptr<DimensionsStorage> storage = weak.lock()) {
                bytes += storage->bytes;
            }
        }
        return bytes;
    }

    std::unordered_map<VkImage, std::vector<TirColorScratch>> tir_color_scratch;
    size_t msaa_scratch_last = static_cast<size_t>(-1);

    VideoCommon::TemporaryBuffers<vk::Buffer> temporary_buffers;
};

class Image : public VideoCommon::ImageBase {
public:
    /// With `with_tiles`, only the tiles given to BindTiles have memory, when the device can do it
    explicit Image(TextureCacheRuntime&, const VideoCommon::ImageInfo& info, GPUVAddr gpu_addr,
                   DAddr cpu_addr, bool with_tiles = false);
    explicit Image(const VideoCommon::NullImageParams&);

    ~Image();

    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    Image(Image&&) = default;
    Image& operator=(Image&&) = default;

    void UploadMemory(VkBuffer buffer, VkDeviceSize offset,
                      std::span<const VideoCommon::BufferImageCopy> copies);

    /// Upload an image produced by a guest compute shader writing its raw swizzled bytes.
    /// Unsupported formats return false without modifying the image.
    bool UploadSwizzledFromBuffer(VkBuffer buffer, VkDeviceSize offset);

    void UploadMemory(const StagingBufferRef& map,
                      std::span<const VideoCommon::BufferImageCopy> copies);

    void DownloadMemory(VkBuffer buffer, size_t offset,
                        std::span<const VideoCommon::BufferImageCopy> copies);

    void DownloadMemory(std::span<VkBuffer> buffers, std::span<size_t> offsets,
                        std::span<const VideoCommon::BufferImageCopy> copies);

    void DownloadMemory(const StagingBufferRef& map,
                        std::span<const VideoCommon::BufferImageCopy> copies);

    /// Whether downloads read depth and stencil apart and pack them into the guest's D24S8 texels.
    [[nodiscard]] bool CanPackDepthStencil() const;

    /// Gives memory full of zeros to tiles. The first call makes the image ready for use.
    void BindTiles(std::span<const uint32_t> indices);

    void UnbindTiles(std::span<const uint32_t> indices);
    /// The image will not be used any more: its tiles keep their memory until it is destroyed
    void KeepTiles();

    [[nodiscard]] VkImage Handle() const noexcept {
        return current_image;
    }

    [[nodiscard]] VkImageAspectFlags AspectMask() const noexcept {
        return aspect_mask;
    }

    /// Returns true when the image is already initialized and mark it as initialized
    [[nodiscard]] bool ExchangeInitialization() noexcept {
        return std::exchange(initialized, true);
    }

    VkImageView StorageImageView(int32_t level) noexcept;

    bool IsRescaled() const noexcept;

    [[nodiscard]] int32_t CurrentLevels() const;

    bool ScaleUp(bool ignore = false);

    bool ScaleDown(bool ignore = false);

    /// Moves the contents to storage with the full view format list. Returns the old storage
    [[nodiscard]] Image AllowAllViewFormats();

private:
    [[nodiscard]] vk::Image CloneStorage(VkImage source, const VideoCommon::ImageInfo & storage_info,
                                         bool has_contents);

    [[nodiscard]] VkFormat PackedDepthStencilHostFormat() const;

    struct ScaleHelperTarget {
        std::unique_ptr<ImageView> view;
        std::unique_ptr<Framebuffer> framebuffer;
    };

    bool BlitScaleHelper(bool scale_up);

    ScaleHelperTarget& HelperTarget(std::vector<ScaleHelperTarget>& targets, VkImage image,
                                    int32_t layer, int32_t level);

    bool NeedsScaleHelper() const;

    Scheduler* scheduler{};
    TextureCacheRuntime* runtime{};

    vk::Image original_image;
    /// Of original_image, when it has tiles
    std::unique_ptr<TiledImage> tiled_image;
    /// The GPU was waited for once to find memory for its tiles
    bool waited_for_tile_memory = false;
    std::vector<vk::ImageView> storage_image_views;
    VkImageAspectFlags aspect_mask = 0;
    bool initialized = false;
    vk::Image scaled_image{};
    VkImage current_image{};

    std::vector<ScaleHelperTarget> original_helper_targets;
    std::vector<ScaleHelperTarget> scaled_helper_targets;
};

class ImageView : public VideoCommon::ImageViewBase {
public:
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::ImageViewInfo&, ImageId, Image&);
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::ImageViewInfo&, ImageId, Image&,
                       VkImage handle);
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::ImageViewInfo&, ImageId, Image&,
                       const SlotVector<Image>&);
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::ImageInfo&,
                       const VideoCommon::ImageViewInfo&, GPUVAddr);
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::NullImageViewParams&);

    ~ImageView();

    uint32_t bindless_slot{};
    uint16_t bindless_written_mask{};

    ImageView(const ImageView&) = delete;
    ImageView& operator=(const ImageView&) = delete;

    ImageView(ImageView&&) noexcept = default;
    ImageView& operator=(ImageView&&) noexcept;

    [[nodiscard]] VkImageView DimensionsView(TextureCacheRuntime& runtime);

    [[nodiscard]] bool HasDimensionsStorage() const noexcept {
        return storage_views && storage_views->dimensions;
    }

    [[nodiscard]] VkImageView DepthView();

    [[nodiscard]] VkImageView StencilView();

    [[nodiscard]] VkImageView ColorView();

    [[nodiscard]] VkImageView StorageView(Shader::TextureType texture_type,
                                          Shader::ImageFormat image_format);

    [[nodiscard]] VkFormat StorageFormat(Shader::ImageFormat image_format) const;

    [[nodiscard]] bool IsRescaled() const noexcept;

    [[nodiscard]] VkImageView Handle(Shader::TextureType texture_type) const noexcept {
        return *image_views[static_cast<size_t>(texture_type)];
    }

    [[nodiscard]] VkImage ImageHandle() const noexcept {
        return image_handle;
    }

    /// True when the view reads the channels of the image as they are stored
    [[nodiscard]] bool HasIdentitySwizzle() const noexcept {
        return identity_swizzle;
    }

    [[nodiscard]] VkImageView RenderTarget() const noexcept {
        return render_target;
    }

    [[nodiscard]] VkSampleCountFlagBits Samples() const noexcept {
        return samples;
    }

    [[nodiscard]] GPUVAddr GpuAddr() const noexcept {
        return gpu_addr;
    }

    [[nodiscard]] uint32_t BufferSize() const noexcept {
        return buffer_size;
    }

private:
    struct StorageViews {
        std::shared_ptr<TextureCacheRuntime::DimensionsStorage> dimensions;
        std::unordered_map<uint64_t, vk::ImageView> by_format;
    };

    [[nodiscard]] vk::ImageView MakeView(
        VkFormat vk_format, VkImageAspectFlags aspect_mask,
        std::optional<Shader::TextureType> texture_type = std::nullopt,
        VkImageUsageFlags usage = 0);

    const Device* device = nullptr;
    const SlotVector<Image>* slot_images = nullptr;
    bool identity_swizzle = false;
    PixelFormat typeless_storage_format{};

    // Declared before the views so Vulkan destroys views before their backing images.
    // One allocation per image dimension: 1D, 2D (including cube/array) and 3D.
    std::array<vk::Image, 3> null_images;
    struct NullStorageImage { vk::Image image; vk::ImageView view; };
    std::unordered_map<uint64_t, NullStorageImage> null_storage_images;
    TextureCacheRuntime* null_runtime = nullptr;
    std::array<vk::ImageView, Shader::NUM_TEXTURE_TYPES> image_views;
    std::unique_ptr<StorageViews> storage_views;
    vk::ImageView depth_view;
    vk::ImageView stencil_view;
    vk::ImageView color_view;
    VkImage image_handle = VK_NULL_HANDLE;
    VkImageView render_target = VK_NULL_HANDLE;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    uint32_t buffer_size = 0;
};

class ImageAlloc : public VideoCommon::ImageAllocBase {};

class Sampler {
public:
    explicit Sampler(TextureCacheRuntime&, const VideoCommon::SamplerInfo&);

    std::array<uint32_t, VideoCommon::Bindless::NUM_SAMPLER_VARIANTS> bindless_slots{};

    [[nodiscard]] VkSampler Handle() const noexcept {
        return *sampler;
    }

    [[nodiscard]] VkSampler HandleWithDefaultAnisotropy() const noexcept {
        return *sampler_default_anisotropy;
    }

    [[nodiscard]] bool HasAddedAnisotropy() const noexcept {
        return static_cast<bool>(sampler_default_anisotropy);
    }

    [[nodiscard]] VideoCommon::Bindless::SamplerVariant VariantFor(
        const ImageView& image_view) const noexcept {
        if (has_integer_variant && image_view.is_integer) [[unlikely]] {
            return VideoCommon::Bindless::SamplerVariant::Integer;
        }
        return HasAddedAnisotropy() && !image_view.SupportsAnisotropy()
                   ? VideoCommon::Bindless::SamplerVariant::DefaultAnisotropy
                   : VideoCommon::Bindless::SamplerVariant::Guest;
    }

    [[nodiscard]] VkSampler Handle(VideoCommon::Bindless::SamplerVariant variant) {
        switch (variant) {
        case VideoCommon::Bindless::SamplerVariant::Integer:
            return IntegerHandle();
        case VideoCommon::Bindless::SamplerVariant::DefaultAnisotropy:
            return *sampler_default_anisotropy;
        default:
            return *sampler;
        }
    }

private:
    [[nodiscard]] vk::Sampler Create(float max_anisotropy, bool integer) const;

    /// Few samplers read integer textures: this one is created on first use
    [[nodiscard]] VkSampler IntegerHandle();

    const Device* device;
    VideoCommon::SamplerInfo info;
    vk::Sampler sampler;
    vk::Sampler sampler_default_anisotropy;
    vk::Sampler sampler_integer;
    /// Integer views cannot be filtered, and their borders are integers
    bool has_integer_variant;
};

class Framebuffer {
public:
    explicit Framebuffer(TextureCacheRuntime& runtime, std::span<ImageView*, NUM_RT> color_buffers,
                         ImageView* depth_buffer, const VideoCommon::RenderTargets& key);

    explicit Framebuffer(TextureCacheRuntime& runtime, ImageView* color_buffer,
                         ImageView* depth_buffer, VkExtent2D extent, bool is_rescaled);

    ~Framebuffer();

    Framebuffer(const Framebuffer&) = delete;
    Framebuffer& operator=(const Framebuffer&) = delete;

    Framebuffer(Framebuffer&&) = default;
    Framebuffer& operator=(Framebuffer&&) noexcept;

    void CreateFramebuffer(TextureCacheRuntime& runtime,
                           std::span<ImageView*, NUM_RT> color_buffers, ImageView* depth_buffer,
                           bool is_rescaled = false);

    [[nodiscard]] VkFramebuffer Handle() const noexcept {
        return *framebuffer;
    }

    [[nodiscard]] VkRenderPass RenderPass() const noexcept {
        return renderpass;
    }

    [[nodiscard]] VkFramebuffer HandleVariant(uint32_t color_scratch_mask) const;
    [[nodiscard]] VkRenderPass RenderPassVariant(uint32_t color_scratch_mask) const;

    /// Render pass clearing the attachments of a RenderPassKey::clear_mask as it begins, or null
    /// when this framebuffer draws them through other images.
    [[nodiscard]] VkRenderPass ClearRenderPass(uint32_t clear_mask) const;

    /// Index of a color slot among the attachments, or of depth for NUM_RT.
    [[nodiscard]] uint32_t AttachmentIndex(size_t slot) const noexcept {
        return slot == NUM_RT ? num_color_buffers : static_cast<uint32_t>(rt_map[slot]);
    }

    [[nodiscard]] uint32_t Layers() const noexcept {
        return framebuffer_layers;
    }

    [[nodiscard]] uint32_t DuplicateColorAttachmentMask() const noexcept {
        return duplicate_color_attachment_mask;
    }

    [[nodiscard]] uint32_t ColorScratchMask(uint32_t color_write_mask) const;

    [[nodiscard]] uint32_t ColorAttachmentAliasMask(size_t slot) const noexcept {
        return color_attachment_alias_masks[slot];
    }

    [[nodiscard]] VkExtent2D RenderArea() const noexcept {
        return render_area;
    }

    [[nodiscard]] VkSampleCountFlagBits Samples() const noexcept {
        return samples;
    }

    [[nodiscard]] uint32_t NumColorBuffers() const noexcept {
        return num_color_buffers;
    }

    // Number of subpass color slots, including gaps before the last valid attachment.
    [[nodiscard]] uint32_t NumColorAttachments() const noexcept {
        return num_color_attachments;
    }

    [[nodiscard]] uint32_t NumImages() const noexcept {
        return num_images;
    }

    [[nodiscard]] std::array<VkImage, 9> Images(uint32_t color_scratch_mask = 0) const noexcept;
    [[nodiscard]] std::array<VkImageSubresourceRange, 9> ImageRanges(
        uint32_t color_scratch_mask = 0) const noexcept;

    [[nodiscard]] bool HasAspectColorBit(size_t index) const noexcept {
        return render_pass_key.color_formats.at(index) != PixelFormat::Invalid &&
               (image_ranges.at(rt_map[index]).aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
    }

    [[nodiscard]] bool HasAspectDepthBit() const noexcept {
        return has_depth;
    }

    [[nodiscard]] bool HasAspectStencilBit() const noexcept {
        return has_stencil;
    }

    [[nodiscard]] bool IsRescaled() const noexcept {
        return is_rescaled;
    }

    /// Loads the 1x color targets into the multisampled images that a pass of this framebuffer
    /// draws instead. Called outside of a render pass, each time one is about to begin.
    void LoadMixedSamplesColor() const;

private:
    struct MixedSamplesColor {
        VkImage target;
        VkImage scratch;
        PixelFormat format;
        VideoCommon::ImageCopy copy;
    };

    struct ScratchColorAttachment {
        vk::Image image;
        vk::ImageView view;
    };

    void EnsureScratchColorAttachment(size_t slot) const;

    // Framebuffers must be destroyed before the scratch views and images they reference.
    mutable std::array<ScratchColorAttachment, NUM_RT> scratch_color_attachments{};
    mutable std::vector<std::pair<uint32_t, vk::Framebuffer>> scratch_framebuffers;
    mutable std::vector<std::pair<uint32_t, VkRenderPass>> scratch_renderpasses;
    mutable std::vector<std::pair<uint32_t, VkRenderPass>> clear_renderpasses;
    TextureCacheRuntime* runtime_ptr{};
    boost::container::small_vector<MixedSamplesColor, 1> mixed_samples_color;
    std::array<VkImageView, NUM_RT * 2 + 1> framebuffer_attachments{};
    uint32_t framebuffer_layers{1};
    uint32_t duplicate_color_attachment_mask{};
    std::array<uint32_t, NUM_RT> color_attachment_alias_masks{};
    mutable std::array<uint32_t, NUM_RT> warned_color_attachment_aliases{};
    mutable uint32_t last_checked_color_write_mask{~uint32_t{0}};
    RenderPassKey render_pass_key{};
    vk::Framebuffer framebuffer;
    VkRenderPass renderpass{};
    VkExtent2D render_area{};
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    uint32_t num_color_buffers = 0;
    uint32_t num_color_attachments = 0;
    uint32_t num_images = 0;
    std::array<VkImage, 9> images{};
    std::array<VkImageSubresourceRange, 9> image_ranges{};
    std::array<size_t, NUM_RT> rt_map{};
    bool has_depth{};
    bool has_stencil{};
    bool is_rescaled{};
};

struct TextureCacheParams {
    static constexpr bool ENABLE_VALIDATION = true;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = true;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;

    using Runtime = Vulkan::TextureCacheRuntime;
    using Image = Vulkan::Image;
    using ImageAlloc = Vulkan::ImageAlloc;
    using ImageView = Vulkan::ImageView;
    using Sampler = Vulkan::Sampler;
    using Framebuffer = Vulkan::Framebuffer;
    using AsyncBuffer = Vulkan::StagingBufferRef;
    using BufferType = VkBuffer;
};

using TextureCache = VideoCommon::TextureCache<TextureCacheParams>;

} // namespace Vulkan
