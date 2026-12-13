// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <span>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

// A 2D ASTC 4x4 image of `size` texels a side and `layers` layers, one level.
VideoCommon::ImageInfo Astc(u32 size, u32 layers, bool opaque) {
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {size, size, 1};
    info.resources = {1, static_cast<s32>(layers)};
    info.layer_stride = (size / 4) * (size / 4) * 16;
    info.rescaleable = true;
    info.astc_opaque = opaque;
    return info;
}

// The info Image::ScaleUp makes its scaled image from, at 2x.
VideoCommon::ImageInfo Scaled(VideoCommon::ImageInfo info) {
    info.size.width *= 2;
    info.size.height *= 2;
    return info;
}

bool SameList(std::span<const VkFormat> a, std::span<const VkFormat> b) {
    return std::ranges::equal(a, b);
}

// ASTC re-compressed as the runtime's default does where the device has no ASTC: opaque ASTC to
// BC1, other ASTC to BC3. Set for the lifetime of a TestRuntime, before its runtime is made.
struct RecompressionOverride {
    RecompressionOverride() {
        Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Bc3);
    }
    ~RecompressionOverride() {
        Settings::SetAstcRecompressionOverride(std::nullopt);
    }
};

// The texture cache runtime of a test device (which skips the test without one).
struct TestRuntime {
    RecompressionOverride recompression;
    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::Device& device = *test.device;
    Vulkan::MemoryAllocator allocator{device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{device, tracker};
    Vulkan::StagingBufferPool staging{device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{device, scheduler};
    Vulkan::BlitImageHelper blit{device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{device};
    Vulkan::UpdateDescriptorQueue queue{device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{device, scheduler, allocator, staging, blit,
                                        render_passes, descriptors, queue};
};

} // Anonymous namespace

TEST_CASE("Opaque ASTC is made as BC1 at its size and at its scaled size",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (!t.device.IsFormatSupported(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
                                    Vulkan::FormatType::Optimal)) {
        SKIP("No BC1 images on this device");
    }
    const auto info = Astc(256, 1, true);
    const auto unscaled = Vulkan::ChooseImageHostFormats(t.runtime, info);
    const auto scaled = Vulkan::ChooseImageHostFormats(t.runtime, Scaled(info));
    CHECK(unscaled.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
    CHECK(unscaled.format_override == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
    CHECK(unscaled.texel_bytes == 8);
    CHECK_FALSE(unscaled.transient_reuse);
    CHECK(scaled.format == unscaled.format);
    CHECK(scaled.format_override == unscaled.format_override);
    CHECK(SameList(scaled.view_formats, unscaled.view_formats));

    // An image made in those formats at the scaled size is BC1: 8 bytes a 4x4 block, under what
    // the BC3 or ASTC image SurfaceFormat would pick (16 bytes a block) needs.
    Vulkan::Image image(t.runtime, Scaled(info), 0x100000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    CHECK(image.CreatedFormat() == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
    CHECK(image.CreatedTexelBytes() == 8);
    CHECK(SameList(image.ViewFormats(), unscaled.view_formats));
    constexpr VkDeviceSize Blocks = (512 / 4) * (512 / 4);
    const VkMemoryRequirements requirements =
        t.device.GetLogical().GetImageMemoryRequirements(image.Handle());
    CHECK(requirements.size >= Blocks * 8);
    CHECK(requirements.size < Blocks * 16);
}

TEST_CASE("A huge ASTC array is made as RGBA8 at its size and at its scaled size",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (t.device.IsOptimalAstcSupported()) {
        SKIP("ASTC is native on this device: no array is decoded to RGBA8");
    }
    // 80 layers of 2048x2048 RGBA8 is over the 1 GiB the decode limit counts.
    const auto info = Astc(2048, 80, false);
    const auto unscaled = Vulkan::ChooseImageHostFormats(t.runtime, info);
    const auto scaled = Vulkan::ChooseImageHostFormats(t.runtime, Scaled(info));
    CHECK(unscaled.format == VK_FORMAT_A8B8G8R8_UNORM_PACK32);
    CHECK(unscaled.texel_bytes == 4);
    CHECK_FALSE(unscaled.transient_reuse);
    CHECK(scaled.format == unscaled.format);
    CHECK(scaled.format_override == unscaled.format_override);
    CHECK(SameList(scaled.view_formats, unscaled.view_formats));
}

TEST_CASE("An image's host formats are chosen for its unscaled size",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (t.device.IsOptimalAstcSupported()) {
        SKIP("ASTC is native on this device: no array is decoded to RGBA8");
    }
    // 20 layers of 2048x2048 RGBA8 is 320 MiB, under the limit; at 2x it is 1.25 GiB, over it.
    // Image::ScaleUp asks with the unscaled info, so the scaled image of such an array keeps the
    // original's format (BC3 here), not RGBA8.
    const auto info = Astc(2048, 20, false);
    const auto unscaled = Vulkan::ChooseImageHostFormats(t.runtime, info);
    const auto scaled = Vulkan::ChooseImageHostFormats(t.runtime, Scaled(info));
    CHECK_FALSE(unscaled.format_override.has_value());
    CHECK(scaled.format_override == VK_FORMAT_A8B8G8R8_UNORM_PACK32);
}
