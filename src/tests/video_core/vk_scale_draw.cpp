// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "common/settings.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using VideoCore::Surface::PixelFormat;

struct ScopedResolution {
    explicit ScopedResolution(Settings::ResolutionSetup setup) {
        Settings::values.resolution_setup.SetValue(setup);
        Settings::values.UpdateRescalingInfo(0);
    }
    ~ScopedResolution() {
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    }

    const Settings::ResolutionSetup previous = Settings::values.resolution_setup.GetValue();
};

/// Watches a device: the layouts the barriers it records take each image from and to, the aspects
/// they name and the sizes of the framebuffers it makes, in order. It counts the depth and stencil
/// clears, and can run out of memory for framebuffers.
class DeviceWatch {
public:
    explicit DeviceWatch(Vulkan::Device& device)
        : dispatch{const_cast<Vulkan::vk::DeviceDispatch&>(device.GetDispatchLoader())} {
        original = dispatch;
        old_layouts.clear();
        new_layouts.clear();
        aspects.clear();
        framebuffers.clear();
        zeta_clears = 0;
        no_framebuffers = false;
        framebuffers_left = Plenty;
        views_left = Plenty;
        dispatch.vkCreateImageView = [](VkDevice logical, const VkImageViewCreateInfo* info,
                                        const VkAllocationCallbacks* callbacks, VkImageView* view) {
            if (views_left == 0) {
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            }
            --views_left;
            return original.vkCreateImageView(logical, info, callbacks, view);
        };
        dispatch.vkCmdPipelineBarrier = [](VkCommandBuffer cmdbuf, VkPipelineStageFlags src,
                                           VkPipelineStageFlags dst, VkDependencyFlags flags,
                                           u32 num_memory, const VkMemoryBarrier* memory,
                                           u32 num_buffers, const VkBufferMemoryBarrier* buffers,
                                           u32 num_images, const VkImageMemoryBarrier* images) {
            Note(std::span{images, num_images});
            original.vkCmdPipelineBarrier(cmdbuf, src, dst, flags, num_memory, memory, num_buffers,
                                          buffers, num_images, images);
        };
        if (original.vkCmdPipelineBarrier2) {
            dispatch.vkCmdPipelineBarrier2 = [](VkCommandBuffer cmdbuf,
                                                const VkDependencyInfo* info) {
                Note(std::span{info->pImageMemoryBarriers, info->imageMemoryBarrierCount});
                original.vkCmdPipelineBarrier2(cmdbuf, info);
            };
        }
        dispatch.vkCreateFramebuffer = [](VkDevice logical, const VkFramebufferCreateInfo* info,
                                          const VkAllocationCallbacks* callbacks,
                                          VkFramebuffer* framebuffer) {
            if (no_framebuffers) {
                throw std::bad_alloc{};
            }
            if (framebuffers_left == 0) {
                throw Vulkan::vk::Exception(framebuffer_error);
            }
            --framebuffers_left;
            {
                std::scoped_lock lock{mutex};
                framebuffers.emplace_back(info->width, info->height);
            }
            return original.vkCreateFramebuffer(logical, info, callbacks, framebuffer);
        };
        dispatch.vkCmdClearDepthStencilImage = [](VkCommandBuffer cmdbuf, VkImage image,
                                                  VkImageLayout layout,
                                                  const VkClearDepthStencilValue* value,
                                                  u32 num_ranges,
                                                  const VkImageSubresourceRange* ranges) {
            ++zeta_clears;
            original.vkCmdClearDepthStencilImage(cmdbuf, image, layout, value, num_ranges, ranges);
        };
    }
    ~DeviceWatch() {
        dispatch = original;
    }

    std::vector<VkImageLayout> OldLayouts(VkImage image) const {
        std::scoped_lock lock{mutex};
        const auto it = old_layouts.find(image);
        return it == old_layouts.end() ? std::vector<VkImageLayout>{} : it->second;
    }

    std::vector<VkImageLayout> NewLayouts(VkImage image) const {
        std::scoped_lock lock{mutex};
        const auto it = new_layouts.find(image);
        return it == new_layouts.end() ? std::vector<VkImageLayout>{} : it->second;
    }

    std::vector<VkImageAspectFlags> Aspects(VkImage image) const {
        std::scoped_lock lock{mutex};
        const auto it = aspects.find(image);
        return it == aspects.end() ? std::vector<VkImageAspectFlags>{} : it->second;
    }

    /// The images the barriers were for.
    std::vector<VkImage> Images() const {
        std::scoped_lock lock{mutex};
        std::vector<VkImage> images;
        for (const auto& [image, layouts] : old_layouts) {
            images.push_back(image);
        }
        return images;
    }

    /// How many images the barriers were for.
    size_t BarrierImages() const {
        std::scoped_lock lock{mutex};
        return old_layouts.size();
    }

    std::vector<std::pair<u32, u32>> Framebuffers() const {
        std::scoped_lock lock{mutex};
        return framebuffers;
    }

    static inline std::atomic<u32> zeta_clears;
    static inline std::atomic<bool> no_framebuffers;
    /// How many more can be made.
    static constexpr u32 Plenty = 0xFFFFFFFF;
    static inline std::atomic<u32> framebuffers_left;
    static inline std::atomic<u32> views_left;
    static inline VkResult framebuffer_error = VK_ERROR_OUT_OF_DEVICE_MEMORY;

private:
    template <typename Barrier>
    static void Note(std::span<const Barrier> barriers) {
        std::scoped_lock lock{mutex};
        for (const Barrier& barrier : barriers) {
            old_layouts[barrier.image].push_back(barrier.oldLayout);
            new_layouts[barrier.image].push_back(barrier.newLayout);
            aspects[barrier.image].push_back(barrier.subresourceRange.aspectMask);
        }
    }

    static inline std::mutex mutex;
    static inline std::map<VkImage, std::vector<VkImageLayout>> old_layouts;
    static inline std::map<VkImage, std::vector<VkImageLayout>> new_layouts;
    static inline std::map<VkImage, std::vector<VkImageAspectFlags>> aspects;
    static inline std::vector<std::pair<u32, u32>> framebuffers;
    static inline Vulkan::vk::DeviceDispatch original;
    Vulkan::vk::DeviceDispatch& dispatch;
};

/// What the driver seems to do with S8_UINT.
enum class S8Uint {
    AsIs,
    NoBlits,
    Unsupported,
};

/// A test device, made again if the driver has to seem to support less of S8_UINT, or to lack
/// VK_EXT_shader_stencil_export.
struct TestDevice : VideoCore::Tests::VulkanTestDevice {
    explicit TestDevice(S8Uint s8_uint_, bool has_stencil_export) {
        if (s8_uint_ == S8Uint::AsIs && has_stencil_export) {
            return;
        }
        if (s8_uint_ != S8Uint::AsIs) {
            HideS8Uint(s8_uint_);
        }
        if (!has_stencil_export) {
            HideStencilExport();
        }
        const VkPhysicalDevice physical = device->GetPhysical();
        device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld), VK_NULL_HANDLE, dld);
    }

private:
    void HideS8Uint(S8Uint s8_uint_) {
        s8_uint = s8_uint_;
        get_format_properties = dld.vkGetPhysicalDeviceFormatProperties;
        dld.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice physical, VkFormat format,
                                                     VkFormatProperties* properties) {
            get_format_properties(physical, format, properties);
            if (format == VK_FORMAT_S8_UINT) {
                if (s8_uint == S8Uint::Unsupported) {
                    *properties = {};
                }
                properties->optimalTilingFeatures &=
                    ~(VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
            }
        };
    }

    void HideStencilExport() {
        enumerate_extensions = dld.vkEnumerateDeviceExtensionProperties;
        dld.vkEnumerateDeviceExtensionProperties = [](VkPhysicalDevice physical, const char* layer,
                                                      u32* count,
                                                      VkExtensionProperties* properties) {
            const VkResult result = enumerate_extensions(physical, layer, count, properties);
            if (properties) {
                for (VkExtensionProperties& extension : std::span{properties, *count}) {
                    if (std::string_view{extension.extensionName} ==
                        VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME) {
                        extension.extensionName[0] = '\0';
                    }
                }
            }
            return result;
        };
    }

    static inline S8Uint s8_uint;
    static inline PFN_vkGetPhysicalDeviceFormatProperties get_format_properties;
    static inline PFN_vkEnumerateDeviceExtensionProperties enumerate_extensions;
};

struct Harness {
    explicit Harness(S8Uint s8_uint = S8Uint::AsIs, bool has_stencil_export = true)
        : test{s8_uint, has_stencil_export} {}

    TestDevice test;
    DeviceWatch watch{*test.device};
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    Vulkan::StagingBufferPool staging{*test.device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{*test.device, scheduler};
    Vulkan::BlitImageHelper blit{*test.device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{*test.device};
    Vulkan::UpdateDescriptorQueue queue{*test.device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{*test.device, scheduler,     allocator,   staging,
                                        blit,         render_passes, descriptors, queue};

    void Finish() {
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Finish();
    }
};

constexpr u32 Size = 32; ///< In samples

VideoCommon::ImageInfo MultisampledInfo(PixelFormat format) {
    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {Size, Size, 1};
    info.resources = {1, 1};
    info.num_samples = 4;
    return info;
}

std::vector<VideoCommon::BufferImageCopy> WholeCopy() {
    return {{
        .buffer_offset = 0,
        .buffer_size = Size * Size * sizeof(u32),
        .buffer_row_length = Size,
        .buffer_image_height = Size,
        .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
        .image_offset = {0, 0, 0},
        .image_extent = {Size, Size, 1},
    }};
}

VideoCommon::ImageInfo SingleSampledInfo(PixelFormat format) {
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    info.num_samples = 1;
    return info;
}

std::vector<VideoCommon::ImageCopy> WholeImageCopy() {
    return {{
        .src_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
        .dst_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
        .src_offset = {0, 0, 0},
        .dst_offset = {0, 0, 0},
        .extent = {Size, Size, 1},
    }};
}

VkFormat HostFormat(const Harness& h, PixelFormat format) {
    return Vulkan::MaxwellToVK::SurfaceFormat(*h.test.device, Vulkan::FormatType::Optimal, false,
                                              format)
        .format;
}

constexpr VkImageAspectFlags DepthAndStencil =
    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;

/// A guest format and the aspects that barriers for its images name on a driver without S8_UINT.
struct FormatAspects {
    PixelFormat format;
    VkImageAspectFlags aspects;
};

/// Stencil alone, and other formats whose barriers name the guest's aspects.
constexpr FormatAspects BarrierFormats[]{
    {PixelFormat::S8_UINT, DepthAndStencil},
    {PixelFormat::A8B8G8R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT},
    {PixelFormat::D32_FLOAT, VK_IMAGE_ASPECT_DEPTH_BIT},
    {PixelFormat::D24_UNORM_S8_UINT, DepthAndStencil},
};

/// Formats with a multisampled upload.
constexpr FormatAspects MultisampledFormats[]{
    {PixelFormat::D24_UNORM_S8_UINT, DepthAndStencil},
    {PixelFormat::D32_FLOAT_S8_UINT, DepthAndStencil},
    {PixelFormat::D32_FLOAT, VK_IMAGE_ASPECT_DEPTH_BIT},
    {PixelFormat::A8B8G8R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT},
};

/// Checks that at least `least` barriers were recorded for `image`, that all of them name `aspects`
/// and that each takes the image from the layout the one before left it in. The first one takes it
/// from UNDEFINED and the last one leaves it in GENERAL, the layout render passes expect.
void CheckBarriers(const Harness& h, VkImage image, VkImageAspectFlags aspects, size_t least) {
    const std::vector<VkImageAspectFlags> named = h.watch.Aspects(image);
    const std::vector<VkImageLayout> from = h.watch.OldLayouts(image);
    const std::vector<VkImageLayout> to = h.watch.NewLayouts(image);
    REQUIRE(named.size() >= least);
    CHECK(std::ranges::count(named, aspects) == std::ssize(named));
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (size_t i = 0; i < from.size(); ++i) {
        CAPTURE(i);
        CHECK(from[i] == layout);
        layout = to[i];
    }
    CHECK(layout == VK_IMAGE_LAYOUT_GENERAL);
}

} // Anonymous namespace

TEST_CASE("The upload of a new multisampled image gives it its layout first",
          "[video_core][vulkan][scale_draw]") {
    // There is no upload for stencil alone, but the image is drawn into all the same
    const PixelFormat format =
        GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT, PixelFormat::S8_UINT);
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
    std::ranges::fill(map.mapped_span, u8{});
    image.UploadMemory(map, copies);
    image.UploadMemory(map, copies);
    h.Finish();
    const std::vector<VkImageLayout> layouts = h.watch.OldLayouts(image.Handle());
    REQUIRE_FALSE(layouts.empty());
    CHECK(layouts.front() == VK_IMAGE_LAYOUT_UNDEFINED);
    // The second upload keeps what the first one wrote
    CHECK(std::ranges::count(layouts, VK_IMAGE_LAYOUT_UNDEFINED) == 1);
    // Stencil alone gets zeros, once
    CHECK(h.watch.zeta_clears == (format == PixelFormat::S8_UINT ? 1U : 0U));
}

TEST_CASE("A multisampled image whose upload fails still gets zeros",
          "[video_core][vulkan][scale_draw]") {
    using VideoCommon::RecycledFill;
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
    std::ranges::fill(map.mapped_span, u8{});
    h.watch.no_framebuffers = true;
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    // As the texture cache does then, for an image in another one's memory
    CHECK(h.runtime.DefineRecycledContents(image, false) == RecycledFill::Zeroed);
    // One with contents keeps them, though a later upload fails
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    CHECK(h.runtime.DefineRecycledContents(image, false) == RecycledFill::HadContents);
    h.watch.no_framebuffers = false;
    image.UploadMemory(map, copies);
    h.Finish();
}

TEST_CASE("A multisampled image whose upload fails gives its scratch image back",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
    std::ranges::fill(map.mapped_span, u8{});
    h.watch.no_framebuffers = true;
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    h.Finish();
    // The image and the scratch image its contents were copied to
    const size_t images = h.watch.BarrierImages();
    REQUIRE(images >= 2);
    // The GPU is done with the scratch image: the next upload takes it again
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    h.Finish();
    CHECK(h.watch.BarrierImages() == images);
}

TEST_CASE("Stencil alone in a format with depth gets its layout with both aspects",
          "[video_core][vulkan][scale_draw]") {
    const bool upload = GENERATE(true, false);
    Harness h{S8Uint::Unsupported};
    if (Vulkan::MaxwellToVK::SurfaceFormat(*h.test.device, Vulkan::FormatType::Optimal, false,
                                           PixelFormat::S8_UINT)
            .format == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    Vulkan::Image image(h.runtime, MultisampledInfo(PixelFormat::S8_UINT), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    if (upload) {
        const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
        const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
        image.UploadMemory(map, copies);
    } else {
        h.runtime.TransitionImageLayout(image);
    }
    h.Finish();
    const std::vector<VkImageAspectFlags> aspects = h.watch.Aspects(image.Handle());
    REQUIRE_FALSE(aspects.empty());
    constexpr VkImageAspectFlags Both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    CHECK(std::ranges::count(aspects, Both) == std::ssize(aspects));
}

TEST_CASE("The first contents of an image give every aspect of its host format a layout",
          "[video_core][vulkan][scale_draw]") {
    const auto [format, aspects] = GENERATE(from_range(BarrierFormats));
    const bool upload = GENERATE(true, false);
    CAPTURE(format, upload);
    Harness h{S8Uint::Unsupported};
    if (HostFormat(h, format) == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    Vulkan::Image image(h.runtime, SingleSampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    // Twice: the second one has to find the layout that the first one left
    if (upload) {
        const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
        const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
        std::ranges::fill(map.mapped_span, u8{});
        image.UploadMemory(map, copies);
        image.UploadMemory(map, copies);
    } else {
        h.runtime.ClearZeroImage(image);
        h.runtime.ClearZeroImage(image);
    }
    h.Finish();
    // Two for each
    CheckBarriers(h, image.Handle(), aspects, 4);
}

TEST_CASE("The barriers of an image copy name every aspect of the host formats",
          "[video_core][vulkan][scale_draw]") {
    const auto [format, aspects] = GENERATE(from_range(BarrierFormats));
    CAPTURE(format);
    Harness h{S8Uint::Unsupported};
    if (HostFormat(h, format) == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    Vulkan::Image src(h.runtime, SingleSampledInfo(format), 0x10000000, 0);
    Vulkan::Image dst(h.runtime, SingleSampledInfo(format), 0x20000000, 0);
    REQUIRE_FALSE(src.OutOfMemory());
    REQUIRE_FALSE(dst.OutOfMemory());
    h.runtime.TransitionImageLayout(src);
    h.runtime.TransitionImageLayout(dst);
    h.runtime.CopyImage(dst, src, WholeImageCopy());
    h.Finish();
    // The first layout, then one before the copy and one after it
    CheckBarriers(h, src.Handle(), aspects, 3);
    CheckBarriers(h, dst.Handle(), aspects, 3);
}

TEST_CASE("The barriers of a copy between stencil and color name every aspect of each host format",
          "[video_core][vulkan][scale_draw]") {
    const bool from_stencil = GENERATE(true, false);
    CAPTURE(from_stencil);
    constexpr PixelFormat format = PixelFormat::S8_UINT;
    Harness h{S8Uint::Unsupported};
    if (HostFormat(h, format) == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    Vulkan::Image stencil(h.runtime, SingleSampledInfo(format), 0x10000000, 0);
    Vulkan::Image color(h.runtime, SingleSampledInfo(PixelFormat::R8_UNORM), 0x20000000, 0);
    REQUIRE_FALSE(stencil.OutOfMemory());
    REQUIRE_FALSE(color.OutOfMemory());
    h.runtime.TransitionImageLayout(stencil);
    h.runtime.TransitionImageLayout(color);
    if (from_stencil) {
        h.runtime.ReinterpretImage(color, stencil, WholeImageCopy());
    } else {
        h.runtime.ReinterpretImage(stencil, color, WholeImageCopy());
    }
    h.Finish();
    CheckBarriers(h, stencil.Handle(), DepthAndStencil, 3);
    CheckBarriers(h, color.Handle(), VK_IMAGE_ASPECT_COLOR_BIT, 3);
}

TEST_CASE("The barriers of an image download name every aspect of the host format",
          "[video_core][vulkan][scale_draw]") {
    const auto [format, aspects] = GENERATE(from_range(BarrierFormats));
    CAPTURE(format);
    Harness h{S8Uint::Unsupported};
    if (HostFormat(h, format) == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    Vulkan::Image image(h.runtime, SingleSampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.DownloadStagingBuffer(copies[0].buffer_size);
    REQUIRE(image.TryDownloadMemory(map, copies));
    h.Finish();
    CheckBarriers(h, image.Handle(), aspects, 3);
}

TEST_CASE("The barriers of a multisampled upload name every aspect of the image and its scratch",
          "[video_core][vulkan][scale_draw]") {
    const auto [format, aspects] = GENERATE(from_range(MultisampledFormats));
    // Without it only the depth of the scratch image is written
    const bool has_stencil_export = GENERATE(true, false);
    CAPTURE(format, has_stencil_export);
    Harness h{S8Uint::AsIs, has_stencil_export};
    if (!has_stencil_export) {
        REQUIRE_FALSE(h.test.device->IsExtShaderStencilExportSupported());
    }
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
    std::ranges::fill(map.mapped_span, u8{});
    image.UploadMemory(map, copies);
    h.Finish();
    const std::vector<VkImage> images = h.watch.Images();
    REQUIRE(std::ranges::count(images, image.Handle()) == 1);
    REQUIRE(images.size() >= 2);
    for (const VkImage handle : images) {
        CAPTURE(handle == image.Handle());
        CheckBarriers(h, handle, aspects, 3);
    }
}

TEST_CASE("The barriers of a multisampled download name every aspect of the image and its scratch",
          "[video_core][vulkan][scale_draw]") {
    const auto [format, aspects] = GENERATE(from_range(MultisampledFormats));
    CAPTURE(format);
    Harness h;
    const VideoCommon::ImageInfo info = MultisampledInfo(format);
    if (!h.runtime.CanDownloadMsaa(info)) {
        SKIP("Stencil isn't downloaded without VK_EXT_shader_stencil_export");
    }
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.DownloadStagingBuffer(copies[0].buffer_size);
    REQUIRE(image.TryDownloadMemory(map, copies));
    h.Finish();
    const std::vector<VkImage> images = h.watch.Images();
    REQUIRE(std::ranges::count(images, image.Handle()) == 1);
    REQUIRE(images.size() >= 2);
    for (const VkImage handle : images) {
        CAPTURE(handle == image.Handle());
        CheckBarriers(h, handle, aspects, 2);
    }
}

TEST_CASE("The barrier after a render pass names every aspect of the host format",
          "[video_core][vulkan][scale_draw]") {
    const auto [format, aspects] = GENERATE(from_range(BarrierFormats));
    const u32 num_samples = GENERATE(1U, 4U);
    CAPTURE(format, num_samples);
    Harness h{S8Uint::Unsupported};
    if (HostFormat(h, format) == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    VideoCommon::ImageInfo info = SingleSampledInfo(format);
    info.num_samples = num_samples;
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const VideoCommon::ImageViewInfo view_info{
        VideoCommon::ImageViewType::e2D, format, {{0, 0}, {1, 1}}};
    Vulkan::ImageView view(h.runtime, view_info, VideoCommon::ImageId{}, image);
    const bool is_color = aspects == VK_IMAGE_ASPECT_COLOR_BIT;
    const u32 size = num_samples == 1 ? Size : Size / 2;
    const Vulkan::Framebuffer framebuffer(h.runtime, is_color ? &view : nullptr,
                                          is_color ? nullptr : &view, VkExtent2D{size, size},
                                          false);
    // What the guest draws to is still what its format has
    CHECK(framebuffer.HasAspectDepthBit() == (format != PixelFormat::S8_UINT && !is_color));
    CHECK(framebuffer.HasAspectStencilBit() ==
          (format == PixelFormat::S8_UINT || format == PixelFormat::D24_UNORM_S8_UINT));
    h.runtime.TransitionImageLayout(image);
    h.scheduler.RequestRenderpass(&framebuffer);
    h.Finish();
    CheckBarriers(h, image.Handle(), aspects, 2);
}

TEST_CASE("Stencil alone in a format with depth is scaled with barriers for both aspects",
          "[video_core][vulkan][scale_draw]") {
    constexpr PixelFormat format = PixelFormat::S8_UINT;
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    Harness h{S8Uint::Unsupported};
    if (HostFormat(h, format) == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    if (!h.test.device->IsFormatSupported(
            HostFormat(h, format), VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT,
            Vulkan::FormatType::Optimal)) {
        SKIP("The driver can't blit the format that takes the place of S8_UINT");
    }
    Vulkan::Image image(h.runtime, SingleSampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    REQUIRE(image.ScaleUp());
    const VkImage scaled = image.Handle();
    REQUIRE(scaled != original);
    REQUIRE(image.ScaleDown());
    h.Finish();
    for (const VkImage handle : {original, scaled}) {
        const std::vector<VkImageAspectFlags> named = h.watch.Aspects(handle);
        // Two for each blit
        REQUIRE(named.size() >= 4);
        CHECK(std::ranges::count(named, DepthAndStencil) == std::ssize(named));
    }
}

TEST_CASE("A new scaled image that is drawn gets its layout first",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    REQUIRE(image.ScaleUp());
    const VkImage scaled = image.Handle();
    REQUIRE(scaled != original);
    REQUIRE(image.ScaleDown());
    REQUIRE(image.ScaleUp());
    h.Finish();
    const std::vector<VkImageLayout> layouts = h.watch.OldLayouts(scaled);
    REQUIRE_FALSE(layouts.empty());
    CHECK(layouts.front() == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(std::ranges::count(layouts, VK_IMAGE_LAYOUT_UNDEFINED) == 1);
}

TEST_CASE("Stencil alone that can't be scaled with a blit is refused a scaled image",
          "[video_core][vulkan][scale_draw]") {
    const auto [samples, s8_uint] =
        GENERATE(std::pair{4U, S8Uint::AsIs}, std::pair{4U, S8Uint::Unsupported},
                 std::pair{1U, S8Uint::NoBlits});
    CAPTURE(samples, s8_uint);
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    Harness h{s8_uint};
    VideoCommon::ImageInfo info = MultisampledInfo(PixelFormat::S8_UINT);
    info.num_samples = samples;
    const VkFormat format =
        Vulkan::MaxwellToVK::SurfaceFormat(*h.test.device, Vulkan::FormatType::Optimal, false,
                                           PixelFormat::S8_UINT)
            .format;
    if (s8_uint == S8Uint::Unsupported && format == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    if (s8_uint == S8Uint::NoBlits && format != VK_FORMAT_S8_UINT) {
        SKIP("The driver has no S8_UINT");
    }
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    h.Finish();
    REQUIRE_FALSE(h.watch.OldLayouts(original).empty());
    const size_t images = h.watch.BarrierImages();
    REQUIRE_FALSE(image.ScaleUp());
    // The texture cache keeps the targets bound with it at their own size, and doesn't ask again
    CHECK(image.scale_refused);
    CHECK_FALSE(image.HasScaled());
    CHECK_FALSE(image.IsRescaled());
    CHECK(image.Handle() == original);
    h.Finish();
    CHECK(h.watch.BarrierImages() == images);
}

TEST_CASE("Stencil alone is scaled where a blit can do it", "[video_core][vulkan][scale_draw]") {
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    Harness h;
    const VkFormat format =
        Vulkan::MaxwellToVK::SurfaceFormat(*h.test.device, Vulkan::FormatType::Optimal, false,
                                           PixelFormat::S8_UINT)
            .format;
    if (!h.test.device->IsFormatSupported(
            format, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT,
            Vulkan::FormatType::Optimal)) {
        SKIP("The driver can't blit the format");
    }
    VideoCommon::ImageInfo info = MultisampledInfo(PixelFormat::S8_UINT);
    info.num_samples = 1;
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    CHECK(image.ScaleUp());
    CHECK_FALSE(image.scale_refused);
    CHECK(image.IsRescaled());
    CHECK(image.Handle() != original);
    h.Finish();
}

TEST_CASE("DrawTexture clips flipped ends and rejects reversed scissors",
          "[video_core][vulkan][scale_draw][draw_texture_bounds]") {
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    Regs regs{};
    Vulkan::DrawTextureState state;
    SECTION("disabled scissor still clips either negative end") {
        const bool flip_x = GENERATE(false, true);
        const Vulkan::Region2D dst{{32, 32}, {flip_x ? -4 : 8, flip_x ? 8 : -4}};
        REQUIRE(Vulkan::ClipDrawTexture(state, dst, regs, false));
        REQUIRE(state.scissor);
        CHECK(state.scissor->offset.x == (flip_x ? 0 : 8));
        CHECK(state.scissor->offset.y == (flip_x ? 8 : 0));
        CHECK(state.scissor->extent.width == (flip_x ? 32 : 24));
        CHECK(state.scissor->extent.height == (flip_x ? 24 : 32));
    }
    SECTION("a reversed guest axis gives an empty intersection") {
        const bool reverse_x = GENERATE(false, true);
        const ScopedResolution resolution{Settings::ResolutionSetup::Res1_2X};
        const bool rescaled = GENERATE(false, true);
        regs.window_origin.mode.Assign(Regs::WindowOrigin::Mode::UpperLeft);
        auto& scissor = regs.scissor_test[0];
        scissor.enable = 1;
        scissor.min_x.Assign(32);
        scissor.min_y.Assign(32);
        scissor.max_x.Assign(reverse_x ? 16 : 48);
        scissor.max_y.Assign(reverse_x ? 48 : 16);
        CHECK_FALSE(Vulkan::ClipDrawTexture(state, {{0, 0}, {64, 64}}, regs, rescaled));
    }
}

TEST_CASE("DrawTexture scales an edge outside the target without moving it inside",
          "[video_core][vulkan][scale_draw][draw_texture_bounds]") {
    SECTION("scaling up") {
        const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
        CHECK(Vulkan::ScaleDrawTextureEdge(-16, false) == -16);
        CHECK(Vulkan::ScaleDrawTextureEdge(-16, true) == -32);
        CHECK(Vulkan::ScaleDrawTextureEdge(0, true) == 0);
        CHECK(Vulkan::ScaleDrawTextureEdge(8, true) == 16);

        const Tegra::Engines::Maxwell3D::Regs regs{};
        const Vulkan::Region2D dst{
            {Vulkan::ScaleDrawTextureEdge(-16, true), Vulkan::ScaleDrawTextureEdge(0, true)},
            {Vulkan::ScaleDrawTextureEdge(8, true), Vulkan::ScaleDrawTextureEdge(8, true)}};
        Vulkan::DrawTextureState state;
        REQUIRE(Vulkan::ClipDrawTexture(state, dst, regs, true));
        REQUIRE(state.scissor);
        CHECK(state.scissor->offset.x == 0);
        CHECK(state.scissor->extent.width == 16);
    }
    SECTION("scaling down") {
        const ScopedResolution resolution{Settings::ResolutionSetup::Res1_2X};
        CHECK(Vulkan::ScaleDrawTextureEdge(-16, true) == -8);
        CHECK(Vulkan::ScaleDrawTextureEdge(-1, true) == -1);
        CHECK(Vulkan::ScaleDrawTextureEdge(1, true) == 1);
    }
}

TEST_CASE("DrawTexture takes the mask and blending of the target it writes",
          "[video_core][vulkan][scale_draw][draw_texture_target]") {
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    Regs regs{};
    const u32 mapped = GENERATE(0u, 1u);
    regs.rt_control.count.Assign(2);
    regs.rt_control.target0.Assign(mapped);
    regs.color_mask[0].raw = 0x1111;
    regs.color_mask[1].raw = 0x0001;
    regs.blend.enable[0] = 1;
    regs.blend.enable[1] = 0;
    regs.blend.color_op = Regs::Blend::Equation::Add_D3D;
    regs.blend.alpha_op = Regs::Blend::Equation::Add_D3D;
    regs.blend.color_source = Regs::Blend::Factor::One_D3D;
    regs.blend.alpha_source = Regs::Blend::Factor::One_D3D;
    regs.blend.color_dest = Regs::Blend::Factor::One_D3D;
    regs.blend.alpha_dest = Regs::Blend::Factor::One_D3D;
    regs.blend_color.r = 0.25f;

    Vulkan::DrawTextureState state;
    Vulkan::SetDrawTextureBlend(state, regs, false);
    Vulkan::FixedPipelineState::BlendingAttachment written;
    written.Refresh(regs, 0);
    CHECK(state.blend_attachment == written.raw);
    CHECK((state.blend_attachment & 0xf) == 0xf);
    CHECK(state.blend_constants[0] == 0.25f);
}

TEST_CASE("DrawTexture clips the scissor without changing its sampling rectangle",
          "[video_core][vulkan][scale_draw][draw_texture]") {
    Vulkan::DrawTextureState state;
    const VideoCommon::Region2D dst{{24, 24}, {40, 40}};
    REQUIRE(state.Clip(dst, {{29, 28}, {7, 8}}));
    REQUIRE(state.scissor);
    CHECK(state.scissor->offset.x == 29);
    CHECK(state.scissor->offset.y == 28);
    CHECK(state.scissor->extent.width == 7);
    CHECK(state.scissor->extent.height == 8);
    REQUIRE(state.Clip(dst, {{0, 0}, {64, 64}}));
    CHECK_FALSE(state.scissor);
    CHECK_FALSE(state.Clip(dst, {{0, 0}, {24, 40}}));
    CHECK_FALSE(state.Clip(dst, {{25, 25}, {1, 0}}));
    REQUIRE(state.Clip({{32, 32}, {-4, -8}}, {{0, 4}, {64, 64}}));
    REQUIRE(state.scissor);
    CHECK(state.scissor->offset.x == 0);
    CHECK(state.scissor->offset.y == 4);
    CHECK(state.scissor->extent.width == 32);
    CHECK(state.scissor->extent.height == 28);
}

namespace {
/// A device that can seem to lack stencil export or native D24S8, as some drivers do.
struct ReadbackDevice : VideoCore::Tests::VulkanTestDevice {
    explicit ReadbackDevice(bool hide_stencil_export, bool no_d24) {
        if (hide_stencil_export) {
            original_enumerate = dld.vkEnumerateDeviceExtensionProperties;
            dld.vkEnumerateDeviceExtensionProperties =
                [](VkPhysicalDevice gpu, const char* layer, uint32_t* count,
                   VkExtensionProperties* props) {
                    const VkResult result = original_enumerate(gpu, layer, count, props);
                    if (result != VK_SUCCESS || props == nullptr || count == nullptr) {
                        return result;
                    }
                    uint32_t kept = 0;
                    for (uint32_t i = 0; i < *count; ++i) {
                        if (std::strcmp(props[i].extensionName,
                                        VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME) != 0) {
                            if (kept != i) {
                                props[kept] = props[i];
                            }
                            ++kept;
                        }
                    }
                    *count = kept;
                    return result;
                };
        }
        if (no_d24) {
            original_format_properties = dld.vkGetPhysicalDeviceFormatProperties;
            dld.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice gpu, VkFormat format,
                                                          VkFormatProperties* properties) {
                original_format_properties(gpu, format, properties);
                if (format == VK_FORMAT_D24_UNORM_S8_UINT ||
                    format == VK_FORMAT_X8_D24_UNORM_PACK32) {
                    *properties = {};
                }
            };
        }
        if (!hide_stencil_export && !no_d24) {
            return;
        }
        const VkPhysicalDevice physical = device->GetPhysical();
        device.reset();
        device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld), VK_NULL_HANDLE, dld);
        if (hide_stencil_export) {
            REQUIRE_FALSE(device->IsExtShaderStencilExportSupported());
        }
        if (no_d24) {
            REQUIRE_FALSE(device->SupportsD24DepthBuffer());
        }
    }
    static inline PFN_vkEnumerateDeviceExtensionProperties original_enumerate;
    static inline PFN_vkGetPhysicalDeviceFormatProperties original_format_properties;
};

struct PlainHarness {
    explicit PlainHarness(bool hide_stencil_export, bool no_d24 = false)
        : test{hide_stencil_export, no_d24} {}

    ReadbackDevice test;
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    Vulkan::StagingBufferPool staging{*test.device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{*test.device, scheduler};
    Vulkan::BlitImageHelper blit{*test.device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{*test.device};
    Vulkan::UpdateDescriptorQueue queue{
        *test.device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{*test.device, scheduler,     allocator,   staging,
                                        blit,         render_passes, descriptors, queue};
};

u32 PackedWord(PixelFormat format, u32 depth, u32 stencil) {
    return format == PixelFormat::S8_UINT_D24_UNORM ? ((depth << 8) | (stencil & 0xffu))
                                                     : (depth | ((stencil & 0xffu) << 24));
}

Vulkan::vk::Buffer CreateReadbackBuffer(PlainHarness& h, size_t bytes) {
    const VkBufferCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    return h.allocator.CreateBuffer(ci, Vulkan::MemoryUsage::Download);
}

std::vector<u32> DownloadWords(PlainHarness& h, Vulkan::Image& image,
                               std::span<const VideoCommon::BufferImageCopy> copies,
                               size_t bytes) {
    Vulkan::vk::Buffer download = CreateReadbackBuffer(h, bytes);
    std::ranges::fill(download.Mapped().first(bytes), u8{0});
    download.Flush();
    image.DownloadMemory(*download, 0, copies);
    h.scheduler.Finish();
    download.Invalidate();
    std::vector<u32> words(bytes / sizeof(u32));
    std::memcpy(words.data(), download.Mapped().data(), bytes);
    return words;
}

void ClearDepthStencil(PlainHarness& h, Vulkan::Image& image, f32 depth, u32 stencil,
                       u32 base_layer = 0) {
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([target = image.Handle(), depth, stencil, base_layer](
                           Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.ClearDepthStencilImage(
            target, VK_IMAGE_LAYOUT_GENERAL, VkClearDepthStencilValue{depth, stencil},
            VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1,
                                    base_layer, 1});
    });
}

void ClearDepth(PlainHarness& h, Vulkan::Image& image, f32 depth, u32 base_layer = 0) {
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([target = image.Handle(), depth, base_layer](
                           Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.ClearDepthStencilImage(
            target, VK_IMAGE_LAYOUT_GENERAL, VkClearDepthStencilValue{depth, 0},
            VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, base_layer, 1});
    });
}

u32 DepthOf(PixelFormat format, u32 word) {
    return format == PixelFormat::S8_UINT_D24_UNORM ? (word >> 8) : (word & 0xffffffu);
}

u32 StencilOf(PixelFormat format, u32 word) {
    return format == PixelFormat::S8_UINT_D24_UNORM ? (word & 0xffu) : (word >> 24);
}

std::vector<u32> TryDownloadWords(PlainHarness& h, Vulkan::Image& image,
                                  std::span<const VideoCommon::BufferImageCopy> copies,
                                  size_t bytes, std::span<const u32> initial, bool& downloaded) {
    Vulkan::vk::Buffer download = CreateReadbackBuffer(h, bytes);
    constexpr u32 Sentinel = 0xdeadbeef;
    std::vector<u32> words(bytes / sizeof(u32), Sentinel);
    if (!initial.empty()) {
        std::memcpy(words.data(), initial.data(), bytes);
    }
    std::memcpy(download.Mapped().data(), words.data(), bytes);
    download.Flush();
    std::array<VkBuffer, 1> buffers{*download};
    std::array<size_t, 1> offsets{0};
    downloaded = image.TryDownloadMemory(buffers, offsets, copies);
    h.scheduler.Finish();
    download.Invalidate();
    std::memcpy(words.data(), download.Mapped().data(), bytes);
    return words;
}
} // Anonymous namespace

TEST_CASE("Plain readback of a 4-sample D24S8 image writes packed depth and stencil",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format = GENERATE(PixelFormat::D32_FLOAT, PixelFormat::S8_UINT_D24_UNORM,
                                        PixelFormat::D24_UNORM_S8_UINT);
    const bool hide_stencil_export = GENERATE(false, true);
    const bool no_d24 = GENERATE(false, true);
    CAPTURE(static_cast<int>(format), hide_stencil_export, no_d24);
    PlainHarness h{hide_stencil_export, no_d24};
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    CHECK(h.runtime.CanDownloadMsaa(info));
    REQUIRE(h.runtime.DefineRecycledContents(image, true) ==
            VideoCommon::RecycledFill::Zeroed);
    const VkImageAspectFlags clear_aspect =
        format == PixelFormat::D32_FLOAT
            ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT}
            : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT};
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([target = image.Handle(), clear_aspect](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.ClearDepthStencilImage(
            target, VK_IMAGE_LAYOUT_GENERAL, VkClearDepthStencilValue{0.25f, 0x11},
            VkImageSubresourceRange{clear_aspect, 0, 1, 0, 1});
    });
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const std::vector<u32> words = DownloadWords(h, image, copies, copies[0].buffer_size);
    const u32 expected = format == PixelFormat::D32_FLOAT
                             ? std::bit_cast<u32>(0.25f)
                             : PackedWord(format, 0x400000, 0x11);
    const auto wrong =
        std::ranges::count_if(words, [expected](u32 word) { return word != expected; });
    UNSCOPED_INFO("first words " << std::hex << words[0] << " " << words[1] << " expected "
                                 << expected);
    CHECK(wrong == 0);
}

TEST_CASE("Plain readback of a 4-sample D24S8 image follows the sample layout",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format =
        GENERATE(PixelFormat::S8_UINT_D24_UNORM, PixelFormat::D24_UNORM_S8_UINT);
    const bool hide_stencil_export = GENERATE(false, true);
    const bool no_d24 = GENERATE(false, true);
    CAPTURE(static_cast<int>(format), hide_stencil_export, no_d24);
    PlainHarness h{hide_stencil_export, no_d24};
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    REQUIRE(h.runtime.DefineRecycledContents(image, true) ==
            VideoCommon::RecycledFill::Zeroed);

    constexpr size_t Texels = size_t{Size} * Size;
    constexpr size_t DepthBytes = Texels * 4;
    const VkFormat host_format =
        Vulkan::MaxwellToVK::SurfaceFormat(*h.test.device, Vulkan::FormatType::Optimal, false,
                                           format)
            .format;
    const bool float_depth = host_format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    std::vector<u32> depth_words(Texels);
    std::vector<u8> stencil_bytes(Texels);
    for (u32 index = 0; index < Texels; ++index) {
        const u32 depth_code = 0x100000u + ((index * 7919u) & 0x3fffffu);
        depth_words[index] = float_depth
                                 ? std::bit_cast<u32>(static_cast<f32>(depth_code) / 16777215.0f)
                                 : depth_code;
        stencil_bytes[index] = static_cast<u8>((index * 37u + 0x11u) & 0xffu);
    }
    const Vulkan::StagingBufferRef upload =
        h.staging.Request(DepthBytes + Texels, Vulkan::MemoryUsage::Upload);
    std::memcpy(upload.mapped_span.data(), depth_words.data(), DepthBytes);
    std::memcpy(upload.mapped_span.data() + DepthBytes, stencil_bytes.data(), Texels);

    VideoCommon::ImageInfo temp_info = info;
    temp_info.num_samples = 1;
    Vulkan::Image temp(h.runtime, temp_info, 0x20000000, 0);
    REQUIRE_FALSE(temp.OutOfMemory());
    h.runtime.TransitionImageLayout(temp);
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([target = temp.Handle(), buffer = upload.buffer,
                        buffer_offset = upload.offset](Vulkan::vk::CommandBuffer cmdbuf) {
        VkBufferImageCopy depth_copy{
            .bufferOffset = buffer_offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {Size, Size, 1},
        };
        cmdbuf.CopyBufferToImage(buffer, target, VK_IMAGE_LAYOUT_GENERAL, depth_copy);
        VkBufferImageCopy stencil_copy = depth_copy;
        stencil_copy.bufferOffset = buffer_offset + DepthBytes;
        stencil_copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        cmdbuf.CopyBufferToImage(buffer, target, VK_IMAGE_LAYOUT_GENERAL, stencil_copy);
    });

    const bool copy_stencil = h.test.device->IsExtShaderStencilExportSupported();
    std::vector<VideoCommon::ImageCopy> image_copies{{
        .src_subresource = {0, 0, 1},
        .dst_subresource = {0, 0, 1},
        .src_offset = {0, 0, 0},
        .dst_offset = {0, 0, 0},
        .extent = {Size >> 1, Size >> 1, 1},
    }};
    h.blit.CopyMSAADepth(h.render_passes, image.Handle(), format, temp.Handle(), format, 4,
                         image_copies, copy_stencil, false);
    if (!copy_stencil) {
        h.scheduler.RequestOutsideRenderPassOperationContext();
        h.scheduler.Record([target = image.Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
            const VkImageMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = target,
                .subresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1,
                                  0, 1},
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
            cmdbuf.ClearDepthStencilImage(
                target, VK_IMAGE_LAYOUT_GENERAL, VkClearDepthStencilValue{0.0f, 0x11},
                VkImageSubresourceRange{VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1});
        });
    }

    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const std::vector<u32> words = DownloadWords(h, image, copies, copies[0].buffer_size);
    REQUIRE(words.size() == Texels);
    size_t wrong = 0;
    for (size_t index = 0; index < words.size(); ++index) {
        const u32 depth_code = 0x100000u + ((static_cast<u32>(index) * 7919u) & 0x3fffffu);
        const u32 stencil = copy_stencil
                                ? ((static_cast<u32>(index) * 37u + 0x11u) & 0xffu)
                                : 0x11u;
        if (words[index] != PackedWord(format, depth_code, stencil)) {
            ++wrong;
        }
    }
    UNSCOPED_INFO("first word " << std::hex << words[0] << " expected "
                                << PackedWord(format, 0x100000u, 0x11u));
    CHECK(wrong == 0);
}

TEST_CASE("Plain readback of a 4-sample D24S8 image follows its copy rectangle and layers",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format =
        GENERATE(PixelFormat::S8_UINT_D24_UNORM, PixelFormat::D24_UNORM_S8_UINT);
    const bool hide_stencil_export = GENERATE(false, true);
    CAPTURE(static_cast<int>(format), hide_stencil_export);
    PlainHarness h{hide_stencil_export};
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    info.resources.layers = 2;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    REQUIRE(h.runtime.DefineRecycledContents(image, true) ==
            VideoCommon::RecycledFill::Zeroed);
    ClearDepthStencil(h, image, 0.25f, 0x11, 0);
    ClearDepthStencil(h, image, 0.75f, 0x5a, 1);

    constexpr u32 RowLength = 12;
    constexpr u32 Rows = 9;
    constexpr u32 Width = 9;
    constexpr u32 Height = 7;
    const VkDeviceSize storage_alignment = h.test.device->GetStorageBufferAlignment();
    const size_t buffer_offset =
        static_cast<size_t>((std::max)(storage_alignment, VkDeviceSize{4})) + 16;
    VideoCommon::BufferImageCopy copy{
        .buffer_offset = buffer_offset,
        .buffer_size = size_t{2} * Rows * RowLength * sizeof(u32),
        .buffer_row_length = RowLength,
        .buffer_image_height = Rows,
        .image_subresource = {0, 0, 2},
        .image_offset = {2, 3, 0},
        .image_extent = {Width, Height, 1},
    };
    constexpr size_t Bytes = 4096;
    Vulkan::vk::Buffer download = CreateReadbackBuffer(h, Bytes);
    constexpr u32 Sentinel = 0xdeadbeef;
    std::vector<u32> words(Bytes / sizeof(u32), Sentinel);
    std::memcpy(download.Mapped().data(), words.data(), Bytes);
    download.Flush();
    image.DownloadMemory(*download, 0, std::span{&copy, 1});
    h.scheduler.Finish();
    download.Invalidate();
    std::memcpy(words.data(), download.Mapped().data(), Bytes);
    const u32 expected[2] = {
        PackedWord(format, 0x400000, 0x11),
        PackedWord(format, 0xbfffff, 0x5a),
    };
    const u32 base_word = static_cast<u32>(copy.buffer_offset / sizeof(u32));
    std::vector<u32> expected_words(words.size(), Sentinel);
    for (u32 layer = 0; layer < 2; ++layer) {
        for (u32 y = 0; y < Height; ++y) {
            for (u32 x = 0; x < Width; ++x) {
                expected_words[base_word + (layer * Rows + y) * RowLength + x] = expected[layer];
            }
        }
    }
    CHECK(words == expected_words);
}

TEST_CASE("Plain readback of a rescaled 4-sample D24S8 image leaves guest stencil alone",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format =
        GENERATE(PixelFormat::S8_UINT_D24_UNORM, PixelFormat::D24_UNORM_S8_UINT);
    const bool hide_stencil_export = GENERATE(false, true);
    const bool no_d24 = GENERATE(false, true);
    CAPTURE(static_cast<int>(format), hide_stencil_export, no_d24);
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    PlainHarness h{hide_stencil_export, no_d24};
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    REQUIRE(image.ScaleUp(true));
    ClearDepthStencil(h, image, 0.75f, 0x5a);

    constexpr u32 Sentinel = 0xdeadbeef;
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    bool downloaded = false;
    const std::vector<u32> words =
        TryDownloadWords(h, image, copies, copies[0].buffer_size, {}, downloaded);
    const u32 expected = PackedWord(format, 0xbfffff, 0x5a);
    if (hide_stencil_export) {
        // Without stencil export, ScaleDown copies depth only. The guest's words stay as they were
        // unless the readback can write the stencil too.
        if (downloaded) {
            for (const u32 word : words) {
                CHECK(word == expected);
            }
        } else {
            for (const u32 word : words) {
                CHECK(word == Sentinel);
            }
        }
    } else {
        REQUIRE(downloaded);
        for (const u32 word : words) {
            CHECK(word == expected);
        }
    }
}

TEST_CASE("Plain readback of an uploaded 4-sample D24S8 image leaves guest stencil alone",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format =
        GENERATE(PixelFormat::S8_UINT_D24_UNORM, PixelFormat::D24_UNORM_S8_UINT);
    const bool scaled = GENERATE(false, true);
    CAPTURE(static_cast<int>(format), scaled);
    const ScopedResolution resolution{scaled ? Settings::ResolutionSetup::Res2X
                                             : Settings::ResolutionSetup::Res1X};
    PlainHarness h{true};
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    if (scaled) {
        REQUIRE(image.ScaleUp(true));
    }

    constexpr size_t Texels = size_t{Size} * Size;
    std::vector<u32> guest(Texels);
    for (u32 index = 0; index < Texels; ++index) {
        const u32 depth = 0x100000u + ((index * 7919u) & 0x3fffffu);
        const u32 stencil = (index * 37u + 0x11u) & 0xffu;
        guest[index] = PackedWord(format, depth, stencil);
    }
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef upload =
        h.staging.Request(copies[0].buffer_size, Vulkan::MemoryUsage::Upload);
    std::memcpy(upload.mapped_span.data(), guest.data(), copies[0].buffer_size);
    image.UploadMemory(upload, copies);
    ClearDepth(h, image, 0.5f);

    bool downloaded = false;
    const std::vector<u32> words = TryDownloadWords(
        h, image, copies, copies[0].buffer_size, guest, downloaded);
    CHECK_FALSE(downloaded);
    CHECK(words == guest);
}

TEST_CASE("Plain readback of a 4-sample D24S8 image without defined stencil leaves guest words alone",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format =
        GENERATE(PixelFormat::S8_UINT_D24_UNORM, PixelFormat::D24_UNORM_S8_UINT);
    const bool defined = GENERATE(false, true);
    CAPTURE(static_cast<int>(format), defined);
    PlainHarness h{true};
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    if (defined) {
        REQUIRE(h.runtime.DefineRecycledContents(image, true) ==
                VideoCommon::RecycledFill::Zeroed);
    } else {
        h.runtime.TransitionImageLayout(image);
    }
    ClearDepth(h, image, 0.5f);

    constexpr u32 Sentinel = 0xdeadbeef;
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    bool downloaded = false;
    const std::vector<u32> words =
        TryDownloadWords(h, image, copies, copies[0].buffer_size, {}, downloaded);
    if (defined) {
        REQUIRE(downloaded);
        for (const u32 word : words) {
            CHECK(DepthOf(format, word) == 0x800000u);
            CHECK(StencilOf(format, word) == 0);
        }
    } else {
        CHECK_FALSE(downloaded);
        for (const u32 word : words) {
            CHECK(word == Sentinel);
        }
    }
}

TEST_CASE("Images are scaled into framebuffers of their size", "[video_core][vulkan][scale_draw]") {
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    // The size in pixels of the scaled image
    const auto [setup, scaled] = GENERATE(std::pair{Settings::ResolutionSetup::Res2X, 32U},
                                          std::pair{Settings::ResolutionSetup::Res1_2X, 8U});
    const ScopedResolution resolution{setup};
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    REQUIRE(image.ScaleUp());
    REQUIRE(image.ScaleDown());
    h.Finish();
    const std::vector<std::pair<u32, u32>> sizes = h.watch.Framebuffers();
    REQUIRE(sizes.size() == 2);
    CHECK(sizes[0] == std::pair{scaled, scaled});
    CHECK(sizes[1] == std::pair{Size / 2, Size / 2});
}

TEST_CASE("An image with layers that can't all be scaled stays at its size",
          "[video_core][vulkan][scale_draw][scale_layers]") {
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    const VkResult error = GENERATE(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_DEVICE_LOST);
    const bool fails_views = GENERATE(false, true);
    if (fails_views && error == VK_ERROR_DEVICE_LOST) {
        return; // The view is null then too.
    }
    CAPTURE(static_cast<int>(format), static_cast<int>(error), fails_views);
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    Harness h;
    VideoCommon::ImageInfo info = MultisampledInfo(format);
    info.resources = {1, 3};
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    h.watch.framebuffer_error = error;
    // Enough for the first layer.
    (fails_views ? h.watch.views_left : h.watch.framebuffers_left) = fails_views ? 5 : 3;
    if (error == VK_ERROR_DEVICE_LOST) {
        CHECK_THROWS_AS(image.ScaleUp(), Vulkan::vk::Exception);
    } else {
        CHECK_FALSE(image.ScaleUp());
        // It is not tried for each draw, and what it is bound with stays at its size too.
        CHECK(image.RefusesScale());
    }
    CHECK_FALSE(image.IsRescaled());
    CHECK(image.Handle() == original);
    h.Finish();
    const size_t made = h.watch.Framebuffers().size();
    h.watch.views_left = DeviceWatch::Plenty;
    h.watch.framebuffers_left = DeviceWatch::Plenty;
    // With memory, everything is made at once, for both directions, and kept.
    CHECK(image.ScaleUp());
    CHECK(image.IsRescaled());
    CHECK(h.watch.Framebuffers().size() == made + 6);
    CHECK(image.ScaleDown());
    CHECK(image.Handle() == original);
    CHECK(image.ScaleUp());
    CHECK(h.watch.Framebuffers().size() == made + 6);
    h.Finish();
}
