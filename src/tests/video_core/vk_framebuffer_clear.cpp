// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/device_memory.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/clear_targets.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/texture_cache/samples_helper.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace VideoCommon {

struct FramebufferTestAccess {
    static void SetDriver(Vulkan::Device& device, VkDriverId driver) {
        device.properties.driver.driverID = driver;
    }

    static void Bind(Vulkan::TextureCache& cache, Vulkan::Image& color, Vulkan::Image& depth) {
        const auto view = [&](Vulkan::Image& image) {
            const ImageViewInfo info{ImageViewType::e2D, image.info.format, {{0, 0}, {1, 1}}};
            return cache.slot_image_views.insert(cache.runtime, info, ImageId{}, image);
        };
        auto& targets = cache.render_targets;
        targets.color_buffer_ids[3] = view(color);
        targets.depth_buffer_id = view(depth);
        // The guest's surface clip is in pixels, an image's size in samples.
        const auto [x, y] = SamplesLog2(color.info.num_samples);
        targets.size = {color.info.size.width >> x, color.info.size.height >> y};
    }

    static void SetSize(Vulkan::TextureCache& cache, Extent2D size) {
        cache.render_targets.size = size;
    }
};

} // namespace VideoCommon

namespace {

using VideoCore::Surface::PixelFormat;
using Texel = std::array<u8, 4>;

constexpr u32 TARGET_SIZE = 4;
constexpr VideoCommon::Region2D FULL_REGION{{0, 0}, {s32(TARGET_SIZE), s32(TARGET_SIZE)}};
constexpr VkClearColorValue ONES{.float32 = {1.0f, 1.0f, 1.0f, 1.0f}};

struct ClearHarness {
    ClearHarness()
        : allocator(*test.device), scheduler(*test.device, tracker),
          staging(*test.device, allocator, scheduler, nullptr, 8),
          descriptors(*test.device, scheduler),
          blit(*test.device, scheduler, tracker, descriptors), render_passes(*test.device),
          queue(*test.device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE),
          runtime(*test.device, scheduler, allocator, staging, blit, render_passes, descriptors,
                  queue) {}

    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::MemoryAllocator allocator;
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler;
    Vulkan::StagingBufferPool staging;
    Vulkan::DescriptorPool descriptors;
    Vulkan::BlitImageHelper blit;
    Vulkan::RenderPassCache render_passes;
    Vulkan::UpdateDescriptorQueue queue;
    Vulkan::TextureCacheRuntime runtime;
};

VideoCommon::ImageInfo TargetInfo(PixelFormat format = PixelFormat::A8B8G8R8_UNORM) {
    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {TARGET_SIZE, TARGET_SIZE, 1};
    info.resources = {1, 1};
    return info;
}

struct Target {
    Target(Vulkan::TextureCacheRuntime& runtime, GPUVAddr gpu_addr,
           PixelFormat format = PixelFormat::A8B8G8R8_UNORM)
        : image(runtime, TargetInfo(format), gpu_addr, 0),
          view(
              runtime,
              VideoCommon::ImageViewInfo(VideoCommon::ImageViewType::e2D, format, {{0, 0}, {1, 1}}),
              VideoCommon::ImageId{}, image) {
        REQUIRE_FALSE(image.OutOfMemory());
    }

    Vulkan::Image image;
    Vulkan::ImageView view;
};

// Moves the targets to the general layout and fills them with `value` (zero by default).
void ZeroTargets(Vulkan::Scheduler& scheduler, std::vector<Target*> targets,
                 VkClearColorValue value = {}) {
    std::vector<VkImage> images;
    for (const Target* target : targets) {
        images.push_back(target->image.Handle());
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([images, value](Vulkan::vk::CommandBuffer cmdbuf) {
        for (const VkImage image : images) {
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            const VkImageMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange = range,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
            cmdbuf.ClearColorImage(image, VK_IMAGE_LAYOUT_GENERAL, value, range);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT |
                                                    VK_ACCESS_MEMORY_WRITE_BIT,
                               });
    });
}

// The first texel of each colour target.
std::vector<Texel> ReadTargets(ClearHarness& h, std::vector<Target*> targets) {
    std::vector<VkImage> images;
    std::vector<Vulkan::StagingBufferRef> downloads;
    for (const Target* target : targets) {
        images.push_back(target->image.Handle());
        downloads.push_back(h.staging.Request(TARGET_SIZE * TARGET_SIZE * 4, Vulkan::MemoryUsage::Download));
    }
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([images, downloads](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               });
        for (size_t i = 0; i < images.size(); ++i) {
            const VkBufferImageCopy copy{
                .bufferOffset = downloads[i].offset,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageOffset = {0, 0, 0},
                .imageExtent = {TARGET_SIZE, TARGET_SIZE, 1},
            };
            cmdbuf.CopyImageToBuffer(images[i], VK_IMAGE_LAYOUT_GENERAL, downloads[i].buffer,
                                     copy);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                               });
    });
    h.scheduler.Finish();
    std::vector<Texel> texels(images.size());
    for (size_t i = 0; i < texels.size(); ++i) {
        std::copy_n(downloads[i].mapped_span.begin(), 4, texels[i].begin());
    }
    return texels;
}

// The stencil of the first texel of a depth-stencil image in the general layout.
u8 ReadStencil(ClearHarness& h, VkImage image) {
    const Vulkan::StagingBufferRef download =
        h.staging.Request(TARGET_SIZE * TARGET_SIZE, Vulkan::MemoryUsage::Download);
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([image, download](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               });
        const VkBufferImageCopy copy{
            .bufferOffset = download.offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {TARGET_SIZE, TARGET_SIZE, 1},
        };
        cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_GENERAL, download.buffer, copy);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                               });
    });
    h.scheduler.Finish();
    return download.mapped_span[0];
}

VideoCommon::RenderTargets TargetsKey() {
    VideoCommon::RenderTargets key{};
    key.size = {TARGET_SIZE, TARGET_SIZE};
    return key;
}

} // namespace

TEST_CASE("A clipped colour clear preserves the cached draw's resolve through retirement",
          "[video_core][vulkan][texture_cache]") {
    using Access = VideoCommon::FramebufferTestAccess;
    ClearHarness h;
    VkDriverId driver = VK_DRIVER_ID_MESA_TURNIP;
    u32 samples = 4;
    SECTION("tiler MSAA") {}
    SECTION("desktop MSAA") { driver = VK_DRIVER_ID_MESA_RADV; }
    SECTION("single-sample tiler") { samples = 1; }
    Access::SetDriver(*h.test.device, driver);
    auto info = TargetInfo();
    info.num_samples = samples;
    info.size = {32, 32, 1};
    Vulkan::Image color(h.runtime, info, 0x100000, 0);
    info.format = PixelFormat::D32_FLOAT;
    info.size = {8, 8, 1};
    Vulkan::Image depth(h.runtime, info, 0x200000, 0);
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager memory{physical};
    auto cache = std::make_unique<Vulkan::TextureCache>(h.runtime, memory);
    Access::Bind(*cache, color, depth);
    const auto* draw = cache->GetFramebuffer();
    REQUIRE(draw->RenderArea().width < cache->GetRenderTargets().size.width);
    // Framebuffers move when the cache grows, so compare handles instead of addresses.
    const VkFramebuffer draw_handle = draw->Handle();
    if (driver != VK_DRIVER_ID_MESA_TURNIP || samples == 1) {
        const auto* clear = cache->GetColorClearFramebuffer(3);
        CHECK(clear->Handle() != draw_handle);
        CHECK(clear->RenderArea().width == cache->GetRenderTargets().size.width);
        CHECK(clear->RenderArea().height == cache->GetRenderTargets().size.height);
        CHECK(cache->GetFramebuffer()->Handle() == draw_handle);
        CHECK(h.runtime.resolve_shadows.empty());
        // The cache's null image is cleared in a command that must run before it goes.
        h.scheduler.Finish();
        return;
    }

    const auto view = *h.runtime.resolve_shadows.at(color.Handle())->view;
    const auto* clear = cache->GetColorClearFramebuffer(3);
    CHECK(h.runtime.pending_resolve_shadows.empty());
    h.runtime.TransitionImageLayout(color);
    h.runtime.TransitionImageLayout(depth);
    REQUIRE(h.scheduler.DeferColorClear(clear, 3, VkClearValue{}));
    const auto* cached = cache->GetFramebuffer();
    CHECK(cached->Handle() == draw_handle);
    h.scheduler.RequestRenderpass(cached);
    const auto tick = h.scheduler.CurrentTick();
    h.scheduler.Finish();
    REQUIRE(h.scheduler.IsFree(tick));
    const auto* current = h.runtime.GetValidResolveShadow(color.Handle());
    REQUIRE(current);
    CHECK(*current->view == view);
    h.runtime.TickFrame();
    const auto* retired = h.runtime.GetValidResolveShadow(color.Handle());
    REQUIRE(retired);
    CHECK(*retired->view == view);
}

// A clear of the depth buffer alone can cover more of it than a cached draw's framebuffer, whose
// color target is smaller, and then resolves into a shadow of another size.
TEST_CASE("A depth clear of another size keeps the cached draw's depth resolve",
          "[video_core][vulkan][texture_cache]") {
    using Access = VideoCommon::FramebufferTestAccess;
    ClearHarness h;
    Access::SetDriver(*h.test.device, VK_DRIVER_ID_MESA_TURNIP);
    auto info = TargetInfo();
    info.num_samples = 4;
    info.size = {8, 8, 1};
    Vulkan::Image color(h.runtime, info, 0x100000, 0);
    info.format = PixelFormat::D32_FLOAT;
    info.size = {32, 32, 1};
    Vulkan::Image depth(h.runtime, info, 0x200000, 0);
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager memory{physical};
    auto cache = std::make_unique<Vulkan::TextureCache>(h.runtime, memory);
    Access::Bind(*cache, color, depth);
    Access::SetSize(*cache, {16, 16});

    const auto* const draw = cache->GetFramebuffer();
    const VkFramebuffer draw_handle = draw->Handle();
    REQUIRE(draw->RenderArea().width == 4);
    if (!h.runtime.resolve_shadows.contains(depth.Handle())) {
        SKIP("The device resolves no depth");
    }
    const VkImageView draw_shadow = *h.runtime.resolve_shadows.at(depth.Handle())->view;
    const auto* const clear = cache->GetFramebuffer(0);
    REQUIRE(clear->Handle() != draw_handle);
    REQUIRE(clear->RenderArea().width == 16);
    CHECK(*h.runtime.resolve_shadows.at(depth.Handle())->view != draw_shadow);

    // The clear's pass ends, and with it the last one that could use the replaced shadow, had the
    // draw's framebuffer not kept it.
    h.runtime.TransitionImageLayout(color);
    h.runtime.TransitionImageLayout(depth);
    h.scheduler.RequestRenderpass(clear);
    h.scheduler.Finish();
    h.runtime.TickFrame();
    CHECK(h.runtime.pending_resolve_shadows.empty());
    const auto* resolved = h.runtime.GetValidResolveShadow(depth.Handle());
    REQUIRE(resolved);
    CHECK(resolved->extent.width == 16);

    const auto* const cached = cache->GetFramebuffer();
    REQUIRE(cached->Handle() == draw_handle);
    h.scheduler.RequestRenderpass(cached);
    h.scheduler.Finish();
    resolved = h.runtime.GetValidResolveShadow(depth.Handle());
    REQUIRE(resolved);
    CHECK(*resolved->view == draw_shadow);
    CHECK(resolved->extent.width == 4);
}

// Slot 0 unbound and slots 1 and 2 bound: the framebuffer packs slot 2's view as its second
// attachment, but the subpass lists colour attachments by guest slot.
TEST_CASE("An in-pass colour clear names the guest slot of its target",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target slot1(h.runtime, 0x100000);
    Target slot2(h.runtime, 0x200000);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[1] = &slot1.view;
    color_buffers[2] = &slot2.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, nullptr, TargetsKey());
    REQUIRE(framebuffer.ColorAttachment(2) == 1u);

    ZeroTargets(h.scheduler, {&slot1, &slot2});
    h.scheduler.RequestRenderpass(&framebuffer);
    h.scheduler.Record([](Vulkan::vk::CommandBuffer cmdbuf) {
        VkClearValue value{};
        value.color.float32[0] = 1.0f;
        const VkClearAttachment attachment{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .colorAttachment = 2,
            .clearValue = value,
        };
        const VkClearRect rect{
            .rect = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}},
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        cmdbuf.ClearAttachments(attachment, rect);
    });
    const auto texels = ReadTargets(h, {&slot1, &slot2});
    CHECK(texels[0] == Texel{0, 0, 0, 0});
    CHECK(texels[1] == Texel{255, 0, 0, 0});
}

namespace {
// What a SPIR-V module says about its output variables.
struct ClearShaderOutputs {
    size_t variables = 0;
    bool array = false;
    // The literal of every Location decoration.
    std::vector<u32> locations;
    // The component type of each output: 'f' float, 'u' unsigned or 's' signed integer.
    std::vector<char> types;
};

ClearShaderOutputs ReadClearShaderOutputs(std::span<const u32> words) {
    constexpr u32 OpTypeInt = 21;
    constexpr u32 OpTypeFloat = 22;
    constexpr u32 OpTypeVector = 23;
    constexpr u32 OpTypeArray = 28;
    constexpr u32 OpTypePointer = 32;
    constexpr u32 OpVariable = 59;
    constexpr u32 OpDecorate = 71;
    constexpr u32 StorageClassOutput = 3;
    constexpr u32 DecorationLocation = 30;
    ClearShaderOutputs outputs;
    std::vector<std::pair<u32, char>> scalars; // type id, kind
    std::vector<std::pair<u32, u32>> vectors;  // type id, component type id
    std::vector<u32> arrays;
    std::vector<std::pair<u32, u32>> output_pointers; // pointer type id, pointee type id
    std::vector<u32> output_variable_types;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        const u32 opcode = words[at] & 0xffff;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        if (opcode == OpTypeInt) {
            scalars.emplace_back(words[at + 1], words[at + 3] != 0 ? 's' : 'u');
        } else if (opcode == OpTypeFloat) {
            scalars.emplace_back(words[at + 1], 'f');
        } else if (opcode == OpTypeVector) {
            vectors.emplace_back(words[at + 1], words[at + 2]);
        } else if (opcode == OpTypeArray) {
            arrays.push_back(words[at + 1]);
        } else if (opcode == OpTypePointer && words[at + 2] == StorageClassOutput) {
            output_pointers.emplace_back(words[at + 1], words[at + 3]);
        } else if (opcode == OpVariable && words[at + 3] == StorageClassOutput) {
            output_variable_types.push_back(words[at + 1]);
        } else if (opcode == OpDecorate && count == 4 && words[at + 2] == DecorationLocation) {
            outputs.locations.push_back(words[at + 3]);
        }
        at += count;
    }
    outputs.variables = output_variable_types.size();
    for (const u32 type : output_variable_types) {
        for (const auto& [pointer, pointee] : output_pointers) {
            if (pointer != type) {
                continue;
            }
            outputs.array |= std::ranges::find(arrays, pointee) != arrays.end();
            for (const auto& [vector, component] : vectors) {
                for (const auto& [scalar, kind] : scalars) {
                    if (vector == pointee && scalar == component) {
                        outputs.types.push_back(kind);
                    }
                }
            }
        }
    }
    return outputs;
}
} // namespace

// Metal refuses a pipeline whose fragment output type doesn't match its colour attachment's
// format, even with a zero write mask on that slot, and MoltenVK refuses an output array ("'color'
// attribute must be made explicit"). So each clear shader variant has one output, of its numeric
// type, at the slot it clears.
TEST_CASE("Each colour clear shader has one output of its type at its slot",
          "[video_core][vulkan][texture_cache]") {
    constexpr std::array numerics{
        std::pair{Vulkan::ClearColorNumeric::Float, 'f'},
        std::pair{Vulkan::ClearColorNumeric::Uint, 'u'},
        std::pair{Vulkan::ClearColorNumeric::Sint, 's'},
    };
    for (const auto& [numeric, kind] : numerics) {
        for (u32 slot = 0; slot < VideoCommon::NUM_RT; ++slot) {
            INFO("numeric " << static_cast<int>(numeric) << " slot " << slot);
            const std::span<const u32> code = Vulkan::ClearColorFragmentCode(numeric, slot);
            REQUIRE(code.size() > 5);
            REQUIRE(code[0] == 0x07230203);
            const ClearShaderOutputs outputs = ReadClearShaderOutputs(code);
            CHECK(outputs.variables == 1);
            CHECK_FALSE(outputs.array);
            CHECK(outputs.locations == std::vector<u32>{slot});
            CHECK(outputs.types == std::vector<char>{kind});
        }
    }
}

// The rasterizer picks the masked clear's numeric type from the render pass's attachment format.
TEST_CASE("A masked colour clear takes the numeric type of its attachment format",
          "[video_core][vulkan][texture_cache]") {
    using Vulkan::ClearColorNumeric;
    using Vulkan::ClearColorNumericOf;
    CHECK(ClearColorNumericOf(PixelFormat::A8B8G8R8_UNORM) == ClearColorNumeric::Float);
    CHECK(ClearColorNumericOf(PixelFormat::A8B8G8R8_SNORM) == ClearColorNumeric::Float);
    CHECK(ClearColorNumericOf(PixelFormat::B5G6R5_UNORM) == ClearColorNumeric::Float);
    CHECK(ClearColorNumericOf(PixelFormat::R32G32B32A32_FLOAT) == ClearColorNumeric::Float);
    CHECK(ClearColorNumericOf(PixelFormat::A8B8G8R8_UINT) == ClearColorNumeric::Uint);
    CHECK(ClearColorNumericOf(PixelFormat::R8_UINT) == ClearColorNumeric::Uint);
    CHECK(ClearColorNumericOf(PixelFormat::R32_UINT) == ClearColorNumeric::Uint);
    CHECK(ClearColorNumericOf(PixelFormat::A8B8G8R8_SINT) == ClearColorNumeric::Sint);
    CHECK(ClearColorNumericOf(PixelFormat::R16_SINT) == ClearColorNumeric::Sint);
    CHECK(ClearColorNumericOf(PixelFormat::R16G16B16A16_SINT) == ClearColorNumeric::Sint);
}

// Blending needs the format's blend feature, which integer formats lack: their clear writes
// through the write mask, with blending off. Float formats blend the clear colour in by the
// channel mask, given as blend constants. Every other slot of the pass writes nothing.
TEST_CASE("The colour clear pipeline blends only float slots and masks integer ones",
          "[video_core][vulkan][texture_cache]") {
    for (const auto numeric : {Vulkan::ClearColorNumeric::Uint, Vulkan::ClearColorNumeric::Sint,
                               Vulkan::ClearColorNumeric::Float}) {
        for (const u8 mask : {u8{0x1}, u8{0x5}, u8{0xA}, u8{0xF}}) {
            const bool is_float = numeric == Vulkan::ClearColorNumeric::Float;
            const Vulkan::ClearColorPipelineKey key{
                .renderpass = VK_NULL_HANDLE,
                .color_slot = 2,
                .num_slots = 4,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .numeric = numeric,
                .color_mask = is_float ? u8{0} : mask,
            };
            INFO("numeric " << static_cast<int>(numeric) << " mask " << int(mask));
            const auto states = Vulkan::MakeClearColorBlendAttachments(key);
            for (u32 slot = 0; slot < states.size(); ++slot) {
                const VkPipelineColorBlendAttachmentState& state = states[slot];
                if (slot != key.color_slot) {
                    CHECK(state.blendEnable == VK_FALSE);
                    CHECK(state.colorWriteMask == 0);
                    continue;
                }
                if (is_float) {
                    CHECK(state.blendEnable == VK_TRUE);
                    CHECK(state.srcColorBlendFactor == VK_BLEND_FACTOR_CONSTANT_COLOR);
                    CHECK(state.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR);
                    CHECK(state.colorWriteMask == 0xF);
                } else {
                    CHECK(state.blendEnable == VK_FALSE);
                    CHECK(state.colorWriteMask == mask);
                }
            }
        }
    }
}

TEST_CASE("A masked colour clear writes only its guest slot",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target slot0(h.runtime, 0x100000);
    Target slot2(h.runtime, 0x200000);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[0] = &slot0.view;
    color_buffers[2] = &slot2.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, nullptr, TargetsKey());

    ZeroTargets(h.scheduler, {&slot0, &slot2});
    h.blit.ClearColor(&framebuffer, 2, 0x1, ONES, Vulkan::ClearColorNumeric::Float, FULL_REGION);
    const auto texels = ReadTargets(h, {&slot0, &slot2});
    CHECK(texels[0] == Texel{0, 0, 0, 0});
    CHECK(texels[1] == Texel{255, 0, 0, 0});
}

// The masked clear's triangle sits at depth 0: with depth and stencil writes on it reset the
// bound depth buffer under the cleared region.
TEST_CASE("A masked colour clear leaves the bound depth buffer alone",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target color(h.runtime, 0x100000);
    VideoCommon::ImageInfo depth_info = TargetInfo();
    depth_info.format = PixelFormat::D32_FLOAT;
    Vulkan::Image depth_image(h.runtime, depth_info, 0x200000, 0);
    REQUIRE_FALSE(depth_image.OutOfMemory());
    Vulkan::ImageView depth_view(h.runtime,
                                 VideoCommon::ImageViewInfo(VideoCommon::ImageViewType::e2D,
                                                            PixelFormat::D32_FLOAT,
                                                            {{0, 0}, {1, 1}}),
                                 VideoCommon::ImageId{}, depth_image);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[0] = &color.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, &depth_view, TargetsKey());

    ZeroTargets(h.scheduler, {&color});
    const VkImage depth = depth_image.Handle();
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([depth](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0,
                               VkImageMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = 0,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = depth,
                                   .subresourceRange = range,
                               });
        cmdbuf.ClearDepthStencilImage(depth, VK_IMAGE_LAYOUT_GENERAL,
                                      VkClearDepthStencilValue{1.0f, 0}, range);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT |
                                                    VK_ACCESS_MEMORY_WRITE_BIT,
                               });
    });
    h.blit.ClearColor(&framebuffer, 0, 0x1, ONES, Vulkan::ClearColorNumeric::Float, FULL_REGION);

    const auto download =
        h.staging.Request(TARGET_SIZE * TARGET_SIZE * 4, Vulkan::MemoryUsage::Download);
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([depth, download](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               });
        const VkBufferImageCopy copy{
            .bufferOffset = download.offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {TARGET_SIZE, TARGET_SIZE, 1},
        };
        cmdbuf.CopyImageToBuffer(depth, VK_IMAGE_LAYOUT_GENERAL, download.buffer, copy);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                               });
    });
    h.scheduler.Finish();
    float depth_value{};
    std::memcpy(&depth_value, download.mapped_span.data(), sizeof(depth_value));
    CHECK(depth_value == 1.0f);
    CHECK(ReadTargets(h, {&color})[0] == Texel{255, 0, 0, 0});
}

// An integer target cannot blend, so the channel mask is its write mask, and the clear writes the
// integer bits from a shader whose output has the target's own type.
TEST_CASE("A masked colour clear of an integer target writes only its channels",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target uint_target(h.runtime, 0x100000, PixelFormat::A8B8G8R8_UINT);
    Target sint_target(h.runtime, 0x200000, PixelFormat::A8B8G8R8_SINT);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[0] = &uint_target.view;
    color_buffers[1] = &sint_target.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, nullptr, TargetsKey());

    ZeroTargets(h.scheduler, {&uint_target, &sint_target},
                VkClearColorValue{.uint32 = {3, 3, 3, 3}});
    // R and B only.
    h.blit.ClearColor(&framebuffer, 0, 0x5, VkClearColorValue{.uint32 = {7, 9, 11, 13}},
                      Vulkan::ClearColorNumeric::Uint, FULL_REGION);
    // G and A only, with negative values.
    h.blit.ClearColor(&framebuffer, 1, 0xA, VkClearColorValue{.int32 = {-7, -9, -11, -13}},
                      Vulkan::ClearColorNumeric::Sint, FULL_REGION);
    const auto texels = ReadTargets(h, {&uint_target, &sint_target});
    CHECK(texels[0] == Texel{7, 3, 11, 3});
    CHECK(texels[1] == Texel{3, static_cast<u8>(-9), 3, static_cast<u8>(-13)});
}

// A pass with a float and an integer target: a clear of either one gave the other an output of
// the wrong type, and Metal refused the pipeline (the clear crashed) though that slot's write mask
// was zero.
TEST_CASE("A masked colour clear next to a target of another type leaves it alone",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target color(h.runtime, 0x100000);
    Target uint_target(h.runtime, 0x200000, PixelFormat::A8B8G8R8_UINT);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[0] = &color.view;
    color_buffers[1] = &uint_target.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, nullptr, TargetsKey());

    ZeroTargets(h.scheduler, {&color});
    ZeroTargets(h.scheduler, {&uint_target}, VkClearColorValue{.uint32 = {3, 3, 3, 3}});
    // R of the float target, then G of the integer one.
    h.blit.ClearColor(&framebuffer, 0, 0x1, ONES, Vulkan::ClearColorNumeric::Float, FULL_REGION);
    h.blit.ClearColor(&framebuffer, 1, 0x2, VkClearColorValue{.uint32 = {5, 5, 5, 5}},
                      Vulkan::ClearColorNumeric::Uint, FULL_REGION);
    const auto texels = ReadTargets(h, {&color, &uint_target});
    CHECK(texels[0] == Texel{255, 0, 0, 0});
    CHECK(texels[1] == Texel{3, 5, 3, 3});
}

// The stencil clear's shader writes no colour; with a write mask on a colour slot of the pass it
// left that slot undefined under the cleared region.
TEST_CASE("A masked stencil clear leaves the colour targets alone",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target color(h.runtime, 0x100000);
    VideoCommon::ImageInfo depth_info = TargetInfo(PixelFormat::D32_FLOAT_S8_UINT);
    Vulkan::Image depth_image(h.runtime, depth_info, 0x200000, 0);
    REQUIRE_FALSE(depth_image.OutOfMemory());
    Vulkan::ImageView depth_view(h.runtime,
                                 VideoCommon::ImageViewInfo(VideoCommon::ImageViewType::e2D,
                                                            PixelFormat::D32_FLOAT_S8_UINT,
                                                            {{0, 0}, {1, 1}}),
                                 VideoCommon::ImageId{}, depth_image);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[0] = &color.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, &depth_view, TargetsKey());

    ZeroTargets(h.scheduler, {&color}, VkClearColorValue{.float32 = {0.2f, 0.4f, 0.6f, 0.8f}});
    const VkImage depth = depth_image.Handle();
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([depth](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                                            0, 1, 0, 1};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               VkImageMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = 0,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = depth,
                                   .subresourceRange = range,
                               });
        cmdbuf.ClearDepthStencilImage(depth, VK_IMAGE_LAYOUT_GENERAL,
                                      VkClearDepthStencilValue{1.0f, 0}, range);
        cmdbuf.PipelineBarrier(
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
            VkMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            });
    });
    // Stencil only, a partial write mask, as the rasterizer sends it here.
    h.blit.ClearDepthStencil(&framebuffer, false, 0.0f, 0x0F, 0x5, 0xFF, FULL_REGION);
    const auto texels = ReadTargets(h, {&color});
    // 0.2, 0.4, 0.6, 0.8 in UNORM8.
    CHECK(texels[0] == Texel{51, 102, 153, 204});
    // The clear itself: the reference under the write mask, over a stencil of 0.
    CHECK(ReadStencil(h, depth) == 0x5);
}

// The test above reads the colour back, which shows the defect only where a driver writes the
// shader's missing output; RADV keeps the contents. The pipeline's blend state is checked here
// instead, on any driver: no colour slot of the pass may be written.
TEST_CASE("The stencil clear pipeline writes no colour slot of its pass",
          "[video_core][vulkan][texture_cache]") {
    // 0: a depth-only pass.
    for (const u32 num_slots : {0u, 1u, 2u, static_cast<u32>(VideoCommon::NUM_RT)}) {
        INFO("colour slots: " << num_slots);
        const Vulkan::BlitDepthStencilPipelineKey key{
            .renderpass = VK_NULL_HANDLE,
            .depth_clear = false,
            .stencil_mask = 0x0F,
            .stencil_compare_mask = 0xFF,
            .stencil_ref = 0x5,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .num_slots = num_slots,
        };
        const VkPipelineColorBlendStateCreateInfo state =
            Vulkan::MakeClearStencilColorBlendState(key);
        REQUIRE(state.attachmentCount == num_slots);
        REQUIRE(state.pAttachments != nullptr);
        for (u32 slot = 0; slot < state.attachmentCount; ++slot) {
            INFO("slot " << slot);
            CHECK(state.pAttachments[slot].colorWriteMask == 0);
            CHECK(state.pAttachments[slot].blendEnable == VK_FALSE);
        }
    }
}

// A clear the game runs under a condition (occlusion queries, say) has to follow it on the GPU.
TEST_CASE("A whole clear follows host conditional rendering",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    if (!h.test.device->IsExtConditionalRendering()) {
        SKIP("The device has no conditional rendering");
    }
    const bool condition = GENERATE(false, true);
    CAPTURE(condition);
    Target target{h.runtime, 0x100000};
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> colors{&target.view};
    const Vulkan::Framebuffer framebuffer{h.runtime, colors, nullptr, TargetsKey()};
    const auto predicate = h.allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = sizeof(u32),
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        Vulkan::MemoryUsage::DeviceLocal);
    ZeroTargets(h.scheduler, {&target});
    h.scheduler.Record([buffer = *predicate, condition](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.FillBuffer(buffer, 0, sizeof(u32), condition ? 1 : 0);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT, 0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT,
                               });
    });

    // As RasterizerVulkan::ClearFramebuffer, for a clear of the whole target.
    VkClearValue red{};
    red.color.float32[0] = 1.0f;
    const bool defer = VideoCommon::CanDeferClear({
        .covers_render_area = true,
        .covers_all_layers = true,
        .writes_all = true,
        .in_render_pass = h.scheduler.IsRenderPassActive(),
        .conditional = true,
    });
    if (!defer) {
        h.scheduler.RequestRenderpass(&framebuffer);
    }
    h.scheduler.Record([buffer = *predicate](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.BeginConditionalRenderingEXT(VkConditionalRenderingBeginInfoEXT{
            .sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT,
            .pNext = nullptr,
            .buffer = buffer,
            .offset = 0,
            .flags = 0,
        });
    });
    if (defer) {
        h.scheduler.DeferColorClear(&framebuffer, 0, red);
        h.scheduler.RequestRenderpass(&framebuffer);
    } else {
        h.scheduler.Record([red](Vulkan::vk::CommandBuffer cmdbuf) {
            const VkClearAttachment attachment{VK_IMAGE_ASPECT_COLOR_BIT, 0, red};
            const VkClearRect rect{{{0, 0}, {TARGET_SIZE, TARGET_SIZE}}, 0, 1};
            cmdbuf.ClearAttachments(attachment, rect);
        });
    }
    h.scheduler.Record(
        [](Vulkan::vk::CommandBuffer cmdbuf) { cmdbuf.EndConditionalRenderingEXT(); });

    const auto texels = ReadTargets(h, {&target});
    CHECK(u32{texels[0][0]} == (condition ? 255u : 0u));
}
