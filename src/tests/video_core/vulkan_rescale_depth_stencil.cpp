// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/settings.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "tests/video_core/vulkan_test_device.h"

namespace {

using VideoCore::Surface::PixelFormat;

struct ResolutionGuard {
    explicit ResolutionGuard(Settings::ResolutionSetup setup)
        : previous{Settings::values.resolution_setup.GetValue()} {
        Settings::values.resolution_setup.SetValue(setup);
        Settings::values.UpdateRescalingInfo(0);
    }
    ~ResolutionGuard() {
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    }
    Settings::ResolutionSetup previous;
};

/// A device, with the depth formats of AMD's drivers if asked: no 24-bit depth, and no blits into
/// D32S8, so depth with stencil is scaled with a draw. It can also have no blits into any format.
struct RescaleDevice : VideoCore::Tests::VulkanTestDevice {
    explicit RescaleDevice(bool amd_depth, bool no_blits_) {
        if (!amd_depth) {
            return;
        }
        static bool no_blits;
        no_blits = no_blits_;
        static PFN_vkGetPhysicalDeviceFormatProperties original;
        const VkPhysicalDevice physical = device->GetPhysical();
        device.reset();
        original = dld.vkGetPhysicalDeviceFormatProperties;
        dld.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice gpu, VkFormat format,
                                                     VkFormatProperties* properties) {
            original(gpu, format, properties);
            if (format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_X8_D24_UNORM_PACK32) {
                *properties = {};
            } else if (format == VK_FORMAT_D32_SFLOAT_S8_UINT) {
                properties->optimalTilingFeatures &=
                    ~VkFormatFeatureFlags{VK_FORMAT_FEATURE_BLIT_DST_BIT};
            }
            if (no_blits) {
                properties->optimalTilingFeatures &=
                    ~VkFormatFeatureFlags{VK_FORMAT_FEATURE_BLIT_DST_BIT};
            }
        };
        device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld), VK_NULL_HANDLE, dld);
        REQUIRE_FALSE(device->SupportsD24DepthBuffer());
        REQUIRE_FALSE(device->IsBlitDepth32Stencil8Supported());
    }
};

struct Harness {
    explicit Harness(bool amd_depth, bool no_blits = false) : test{amd_depth, no_blits} {}

    RescaleDevice test;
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
};

constexpr u32 Width = 64;
constexpr u32 Height = 32;
constexpr size_t Bytes = size_t{Width} * Height * sizeof(u32);
constexpr VideoCommon::BufferImageCopy WholeImage{
    .buffer_offset = 0,
    .buffer_size = Bytes,
    .buffer_row_length = Width,
    .buffer_image_height = Height,
    .image_subresource = {0, 0, 1},
    .image_offset = {0, 0, 0},
    .image_extent = {Width, Height, 1},
};

VideoCommon::ImageInfo Info(PixelFormat format, u32 samples) {
    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {Width, Height, 1};
    info.resources = {1, 1};
    info.num_samples = samples;
    return info;
}

std::vector<u32> Read(Harness& h, Vulkan::Image& image) {
    auto download = Vulkan::CreateWrappedBuffer(h.allocator, Bytes, Vulkan::MemoryUsage::Download);
    std::ranges::fill(download.Mapped().first(Bytes), u8{0});
    download.Flush();
    image.DownloadMemory(*download, 0, std::span{&WholeImage, 1});
    h.scheduler.Finish();
    download.Invalidate();
    std::vector<u32> texels(size_t{Width} * Height);
    std::memcpy(texels.data(), download.Mapped().data(), Bytes);
    return texels;
}

} // Anonymous namespace

// Metroid Prime 4's scan visor reads its D24S8 pick target back while it renders at a higher
// resolution, so the scaled-down copy must hold what was drawn at the scaled size. AMD's driver
// has no blit destination for D32_SFLOAT_S8_UINT, which takes the shader path (#3222).
TEST_CASE("A rescaled D24S8 image reads back what was drawn at the scaled size",
          "[video_core][vulkan][rescale]") {
    const bool amd_depth = GENERATE(false, true);
    CAPTURE(amd_depth);
    const ResolutionGuard resolution{Settings::ResolutionSetup::Res2X};
    Harness h{amd_depth};
    if (amd_depth && !h.test.device->IsExtShaderStencilExportSupported()) {
        return; // The draw can't write stencil.
    }
    Vulkan::Image image(h.runtime, Info(PixelFormat::S8_UINT_D24_UNORM, 1), 0x10000000, 0);
    h.runtime.TransitionImageLayout(image);
    REQUIRE(image.ScaleUp(true));

    // The guest draws into the scaled image, after ScaleUp filled it: depth 0.75 (0xBFFFFF in
    // D24) and stencil 0x5A.
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([target = image.Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkImageSubresourceRange range{
            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
        cmdbuf.ClearDepthStencilImage(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VkClearDepthStencilValue{0.75f, 0x5a}, range);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
    });

    const std::vector<u32> words = Read(h, image);
    constexpr u32 expected = (0xbfffffU << 8) | 0x5aU;
    const auto wrong = std::ranges::count_if(words, [](u32 word) { return word != expected; });
    UNSCOPED_INFO("first word " << std::hex << words.front());
    CHECK(wrong == 0);
}

// The Duskbloods' half-size depth was replaced by its own top left quarter, twice as large and in
// squares, each time it was scaled up on RADV (#3478).
TEST_CASE("Scaling an image up and down carries its contents both ways",
          "[video_core][vulkan][rescale]") {
    const auto format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT,
                                 PixelFormat::S8_UINT_D24_UNORM);
    const u32 samples = GENERATE(1U, 4U);
    const bool amd_depth = GENERATE(false, true);
    const auto setup = GENERATE(Settings::ResolutionSetup::Res3_2X,
                                Settings::ResolutionSetup::Res2X, Settings::ResolutionSetup::Res3X);
    const bool is_color = format == PixelFormat::A8B8G8R8_UNORM;
    if (is_color && (samples == 1 || amd_depth)) {
        return; // One sample is scaled with a linear filter, which doesn't return the same texels.
    }
    CAPTURE(static_cast<int>(format), samples, amd_depth, static_cast<int>(setup));
    const ResolutionGuard resolution{setup};
    Harness h{amd_depth};
    if (samples == 1 && format == PixelFormat::S8_UINT_D24_UNORM &&
        h.test.device->SupportsD24DepthBuffer()) {
        return; // The driver's own blit, which may round a D24 depth.
    }
    if (format == PixelFormat::S8_UINT_D24_UNORM &&
        !h.test.device->IsExtShaderStencilExportSupported()) {
        return; // The draw can't write stencil.
    }
    Vulkan::Image image(h.runtime, Info(format, samples), 0x10000000, 0);
    h.runtime.TransitionImageLayout(image);
    std::vector<u32> pattern(size_t{Width} * Height);
    for (u32 i = 0; i < pattern.size(); ++i) {
        const u32 value = 0x010203 * (i % 61 + 1); // Low enough for D24 to survive float32
        pattern[i] = format == PixelFormat::D32_FLOAT
                         ? std::bit_cast<u32>(static_cast<f32>(i + 1) / 4096.0f)
                     : is_color ? value | 0xff000000
                                : (value << 8) | (i % 249 + 1);
    }
    const Vulkan::StagingBufferRef upload = h.staging.Request(Bytes, Vulkan::MemoryUsage::Upload);
    std::memcpy(upload.mapped_span.data(), pattern.data(), Bytes);
    image.UploadMemory(upload, std::span{&WholeImage, 1});

    const std::vector<u32> before = Read(h, image);
    REQUIRE(std::ranges::count(before, before.front()) < std::ssize(before));

    const VkImage original = image.Handle();
    REQUIRE(image.ScaleUp());
    REQUIRE(image.Handle() != original);
    // What is left in the original must not be what comes back.
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([original, is_color, format](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkImageAspectFlags aspect =
            is_color ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                     : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} |
                           (format == PixelFormat::S8_UINT_D24_UNORM
                                ? VkImageAspectFlags{VK_IMAGE_ASPECT_STENCIL_BIT}
                                : VkImageAspectFlags{});
        const VkImageSubresourceRange range{aspect, 0, 1, 0, 1};
        const VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
        if (is_color) {
            cmdbuf.ClearColorImage(original, VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, range);
        } else {
            cmdbuf.ClearDepthStencilImage(original, VK_IMAGE_LAYOUT_GENERAL,
                                          VkClearDepthStencilValue{}, range);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
    });

    // Not compared as a whole: a failure would print every texel.
    const std::vector<u32> after = Read(h, image);
    CHECK(std::ranges::equal(before, after));
}

// Only the first level of the first layer was scaled with a draw. The others were undefined in the
// scaled image, and the guest got back what they held before they were drawn.
TEST_CASE("Scaling with a draw carries every layer and level both ways",
          "[video_core][vulkan][rescale][scale_layers]") {
    static constexpr u32 LevelWidth = 62; // Its third level is rounded another way once scaled
    static constexpr u32 LevelHeight = 30;
    struct Shape {
        u32 samples;
        s32 layers;
        s32 levels;
    };
    const auto format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT,
                                 PixelFormat::S8_UINT_D24_UNORM);
    // An image with several samples has one level. No guest image with levels is known to be scaled
    // with a draw: this scales one directly.
    const Shape shape = GENERATE(Shape{4, 3, 1}, Shape{1, 3, 1}, Shape{1, 1, 3}, Shape{1, 2, 3});
    const auto setup =
        GENERATE(Settings::ResolutionSetup::Res3_2X, Settings::ResolutionSetup::Res2X);
    CAPTURE(static_cast<int>(format), shape.samples, shape.layers, shape.levels,
            static_cast<int>(setup));
    const bool is_color = format == PixelFormat::A8B8G8R8_UNORM;
    const bool has_stencil = format == PixelFormat::S8_UINT_D24_UNORM;
    const ResolutionGuard resolution{setup};
    Harness h{true, true};
    if (has_stencil && !h.test.device->IsExtShaderStencilExportSupported()) {
        SKIP("The draw can't write stencil");
    }
    if (shape.levels > 1 && h.test.device->GetDriverID() == VK_DRIVER_ID_MESA_LLVMPIPE) {
        // Through a view of any level but the first, its samplers with unnormalized coordinates
        // read only ones (Mesa 26.2.4).
        SKIP("lavapipe can't sample other levels here");
    }
    VideoCommon::ImageInfo info = Info(format, shape.samples);
    info.size = {LevelWidth, LevelHeight, 1};
    info.resources = {shape.levels, shape.layers};
    Vulkan::Image image(h.runtime, info, 0x10000000, 0);
    h.runtime.TransitionImageLayout(image);

    std::vector<VideoCommon::BufferImageCopy> copies;
    std::vector<u32> pattern;
    for (s32 level = 0; level < shape.levels; ++level) {
        const u32 width = LevelWidth >> level;
        const u32 height = LevelHeight >> level;
        for (s32 layer = 0; layer < shape.layers; ++layer) {
            const u32 part = static_cast<u32>(copies.size()) + 1;
            copies.push_back({
                .buffer_offset = pattern.size() * sizeof(u32),
                .buffer_size = size_t{width} * height * sizeof(u32),
                .buffer_row_length = width,
                .buffer_image_height = height,
                .image_subresource = {level, layer, 1},
                .image_offset = {0, 0, 0},
                .image_extent = {width, height, 1},
            });
            for (u32 i = 0; i < width * height; ++i) {
                // One sample of color is scaled with a filter, which keeps only a flat one.
                const u32 texel = is_color && shape.samples == 1 ? 0 : i % 61;
                const u32 value = part * 0x100000 + texel * 0x0101 + 1;
                pattern.push_back(format == PixelFormat::D32_FLOAT
                                      ? std::bit_cast<u32>(static_cast<f32>(value) / 0x1000000)
                                  : is_color ? value | 0xff000000
                                             : (value << 8) | (part * 16 + i % 13));
            }
        }
    }
    const size_t bytes = pattern.size() * sizeof(u32);
    const Vulkan::StagingBufferRef upload = h.staging.Request(bytes, Vulkan::MemoryUsage::Upload);
    std::memcpy(upload.mapped_span.data(), pattern.data(), bytes);
    image.UploadMemory(upload, copies);
    const auto read = [&] {
        auto download =
            Vulkan::CreateWrappedBuffer(h.allocator, bytes, Vulkan::MemoryUsage::Download);
        std::ranges::fill(download.Mapped().first(bytes), u8{0});
        download.Flush();
        image.DownloadMemory(*download, 0, copies);
        h.scheduler.Finish();
        download.Invalidate();
        std::vector<u32> texels(pattern.size());
        std::memcpy(texels.data(), download.Mapped().data(), bytes);
        return texels;
    };
    const auto clear = [&h, is_color, has_stencil](VkImage handle) {
        h.scheduler.RequestOutsideRenderPassOperationContext();
        h.scheduler.Record([handle, is_color, has_stencil](Vulkan::vk::CommandBuffer cmdbuf) {
            const VkImageAspectFlags aspect =
                is_color      ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                : has_stencil ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} |
                                    VkImageAspectFlags{VK_IMAGE_ASPECT_STENCIL_BIT}
                              : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT};
            const VkImageSubresourceRange range{aspect, 0, VK_REMAINING_MIP_LEVELS, 0,
                                                VK_REMAINING_ARRAY_LAYERS};
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
            if (is_color) {
                cmdbuf.ClearColorImage(handle, VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, range);
            } else {
                cmdbuf.ClearDepthStencilImage(handle, VK_IMAGE_LAYOUT_GENERAL,
                                              VkClearDepthStencilValue{}, range);
            }
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
        });
    };
    const std::vector<u32> before = read();
    for (size_t i = 0; i < copies.size(); ++i) {
        // Each part has contents of its own.
        REQUIRE(before[copies[i].buffer_offset / sizeof(u32)] != 0);
        REQUIRE((i == 0 || before[copies[i].buffer_offset / sizeof(u32)] !=
                               before[copies[i - 1].buffer_offset / sizeof(u32)]));
    }
    const VkImage original = image.Handle();
    REQUIRE(image.ScaleUp());
    REQUIRE(image.Handle() != original);
    // Nor what a new image held. Each level is drawn to its last texel, where nothing is zero.
    clear(image.Handle());
    REQUIRE(image.ScaleDown(true));
    REQUIRE(image.ScaleUp());
    if (shape.samples == 1) {
        const auto& scaling = Settings::values.resolution_info;
        const u32 scaled_width = scaling.ScaleUp(LevelWidth);
        const u32 scaled_height = scaling.ScaleUp(LevelHeight);
        std::vector<VkBufferImageCopy> levels;
        u32 texels = 0;
        for (s32 level = 0; level < shape.levels; ++level) {
            const VkExtent3D extent{scaled_width >> level, scaled_height >> level, 1};
            const auto layers = static_cast<u32>(shape.layers);
            const VkImageAspectFlags aspect =
                is_color ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
            levels.push_back({.bufferOffset = texels * sizeof(u32),
                              .bufferRowLength = 0,
                              .bufferImageHeight = 0,
                              .imageSubresource = {aspect, static_cast<u32>(level), 0, layers},
                              .imageOffset = {0, 0, 0},
                              .imageExtent = extent});
            texels += extent.width * extent.height * layers;
        }
        auto scaled = Vulkan::CreateWrappedBuffer(h.allocator, texels * sizeof(u32),
                                                  Vulkan::MemoryUsage::Download);
        h.scheduler.RequestOutsideRenderPassOperationContext();
        h.scheduler.Record(
            [src = image.Handle(), dst = *scaled, levels](Vulkan::vk::CommandBuffer cmdbuf) {
                static constexpr VkMemoryBarrier barrier{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_HOST_READ_BIT,
                };
                constexpr VkPipelineStageFlags all =
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT;
                cmdbuf.PipelineBarrier(all, all, 0, barrier);
                cmdbuf.CopyImageToBuffer(src, VK_IMAGE_LAYOUT_GENERAL, dst, levels);
                cmdbuf.PipelineBarrier(all, all, 0, barrier);
            });
        h.scheduler.Finish();
        scaled.Invalidate();
        std::vector<u32> words(texels);
        std::memcpy(words.data(), scaled.Mapped().data(), texels * sizeof(u32));
        CHECK(std::ranges::count(words, 0U) == 0);
    }
    // What is left in the original must not be what comes back.
    clear(original);
    const std::vector<u32> after = read();
    u32 part = 0;
    for (const auto& copy : copies) {
        const size_t first = copy.buffer_offset / sizeof(u32);
        const size_t size = copy.buffer_size / sizeof(u32);
        u32 wrong = 0;
        for (size_t i = 0; i < size; ++i) {
            const size_t x = i % copy.image_extent.width;
            const size_t y = i / copy.image_extent.width;
            // The filter mixes the sampler's border into the texels at the edges.
            const bool filtered = is_color && shape.samples == 1 &&
                                  (x == 0 || x + 1 == copy.image_extent.width || y == 0 ||
                                   y + 1 == copy.image_extent.height);
            wrong += !filtered && before[first + i] != after[first + i];
        }
        INFO("Part " << part++ << " of " << size << " texels, first " << std::hex << after[first]
                     << ", not " << before[first]);
        CHECK(wrong == 0);
    }
}
