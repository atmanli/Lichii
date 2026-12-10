// SPDX-FileCopyrightText: Copyright (c) 2018 Intel Corporation
// SPDX-FileCopyrightText: Copyright (c) 2021 Pascal Gilcher
// SPDX-License-Identifier: Apache-2.0
// Modified for Lichii's Vulkan presentation pipeline.

#include "common/div_ceil.h"
#include "video_core/host_shaders/cmaa2_apply_frag_spv.h"
#include "video_core/host_shaders/cmaa2_edge_detect_comp_spv.h"
#include "video_core/host_shaders/cmaa2_process_comp_spv.h"
#include "video_core/host_shaders/fxaa_vert_spv.h"
#include "video_core/renderer_vulkan/present/cmaa2.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"

#include <tuple>

namespace Vulkan {

namespace {

constexpr VkFormat COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat EDGES_FORMAT = VK_FORMAT_R8_UNORM;
constexpr std::array<VkImageSubresourceRange, 1> COLOR_SUBRESOURCE_RANGE{{{
    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
    .baseMipLevel = 0,
    .levelCount = 1,
    .baseArrayLayer = 0,
    .layerCount = 1,
}}};

VkImageMemoryBarrier MakeImageBarrier(VkImage image, VkAccessFlags src_access,
                                      VkAccessFlags dst_access) {
    return VkImageMemoryBarrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
}

VkDescriptorImageInfo MakeImageInfo(VkSampler sampler, VkImageView view) {
    return VkDescriptorImageInfo{
        .sampler = sampler,
        .imageView = view,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
}

} // namespace

CMAA2::CMAA2(const Device& device, MemoryAllocator& allocator, size_t image_count,
             VkExtent2D extent)
    : m_allocator(allocator), m_extent(extent), m_image_count(image_count) {
    CreateImages(device);
    CreateRenderPasses(device);
    CreateSampler(device);
    CreateShaders(device);
    CreateDescriptorPool(device);
    CreateDescriptorSetLayouts(device);
    CreateDescriptorSets(device);
    CreatePipelineLayouts(device);
    CreatePipelines(device);
}

CMAA2::~CMAA2() = default;

void CMAA2::CreateImages(const Device& device) {
    m_frames.resize(m_image_count);
    for (Frame& frame : m_frames) {
        frame.edges_image = CreateWrappedImage(m_allocator, m_extent, EDGES_FORMAT);
        frame.edges_view = CreateWrappedImageView(device, frame.edges_image, EDGES_FORMAT);
        for (size_t i = 0; i < frame.deferred_images.size(); ++i) {
            frame.deferred_images[i] = CreateWrappedImage(m_allocator, m_extent, COLOR_FORMAT);
            frame.deferred_views[i] =
                CreateWrappedImageView(device, frame.deferred_images[i], COLOR_FORMAT);
        }
        frame.output_image = CreateWrappedImage(m_allocator, m_extent, COLOR_FORMAT);
        frame.output_view = CreateWrappedImageView(device, frame.output_image, COLOR_FORMAT);
    }
}

void CMAA2::CreateRenderPasses(const Device& device) {
    m_renderpass = CreateWrappedRenderPass(device, COLOR_FORMAT);
    for (Frame& frame : m_frames) {
        frame.framebuffer =
            CreateWrappedFramebuffer(device, m_renderpass, frame.output_view, m_extent);
    }
}

void CMAA2::CreateSampler(const Device& device) {
    m_sampler = CreateWrappedSampler(device, VK_FILTER_NEAREST);
}

void CMAA2::CreateShaders(const Device& device) {
    m_edge_shader = CreateWrappedShaderModule(device, CMAA2_EDGE_DETECT_COMP_SPV);
    m_process_shader = CreateWrappedShaderModule(device, CMAA2_PROCESS_COMP_SPV);
    m_vertex_shader = CreateWrappedShaderModule(device, FXAA_VERT_SPV);
    m_apply_shader = CreateWrappedShaderModule(device, CMAA2_APPLY_FRAG_SPV);
}

void CMAA2::CreateDescriptorPool(const Device& device) {
    m_descriptor_pool = CreateWrappedDescriptorPool(
        device, 7 * m_image_count, 3 * m_image_count,
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE});
}

void CMAA2::CreateDescriptorSetLayouts(const Device& device) {
    m_descriptor_set_layouts[EdgeDetection] = CreateWrappedDescriptorSetLayout(
        device, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        VK_SHADER_STAGE_COMPUTE_BIT);
    m_descriptor_set_layouts[Process] = CreateWrappedDescriptorSetLayout(
        device,
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        VK_SHADER_STAGE_COMPUTE_BIT);
    m_descriptor_set_layouts[Apply] = CreateWrappedDescriptorSetLayout(
        device,
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
}

void CMAA2::CreateDescriptorSets(const Device& device) {
    const std::vector<VkDescriptorSetLayout> layouts{
        *m_descriptor_set_layouts[EdgeDetection],
        *m_descriptor_set_layouts[Process],
        *m_descriptor_set_layouts[Apply],
    };
    for (Frame& frame : m_frames) {
        frame.descriptor_sets = CreateWrappedDescriptorSets(m_descriptor_pool, layouts);
    }
}

void CMAA2::CreatePipelineLayouts(const Device& device) {
    for (size_t i = 0; i < MaxStage; ++i) {
        m_pipeline_layouts[i] = CreateWrappedPipelineLayout(device, m_descriptor_set_layouts[i]);
    }
}

void CMAA2::CreatePipelines(const Device& device) {
    m_edge_pipeline =
        CreateWrappedComputePipeline(device, m_pipeline_layouts[EdgeDetection], *m_edge_shader);
    m_process_pipeline =
        CreateWrappedComputePipeline(device, m_pipeline_layouts[Process], *m_process_shader);
    m_apply_pipeline = CreateWrappedPipeline(device, m_renderpass, m_pipeline_layouts[Apply],
                                             std::tie(m_vertex_shader, m_apply_shader));
}

void CMAA2::UpdateDescriptorSets(const Device& device, VkImageView input_view, size_t image_index) {
    Frame& frame = m_frames[image_index];
    std::vector<VkDescriptorImageInfo> image_infos;
    std::vector<VkWriteDescriptorSet> updates;
    image_infos.reserve(12);
    updates.reserve(12);

    const auto write_sampled = [&](VkDescriptorSet set, u32 binding, VkImageView view) {
        updates.push_back(CreateWriteDescriptorSet(image_infos, *m_sampler, view, set, binding));
    };
    const auto write_storage = [&](VkDescriptorSet set, u32 binding, VkImageView view) {
        image_infos.push_back(MakeImageInfo(VK_NULL_HANDLE, view));
        updates.push_back(VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = set,
            .dstBinding = binding,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &image_infos.back(),
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        });
    };

    VkDescriptorSet set = frame.descriptor_sets[EdgeDetection];
    write_sampled(set, 0, input_view);
    write_storage(set, 1, *frame.edges_view);

    set = frame.descriptor_sets[Process];
    write_sampled(set, 0, input_view);
    write_sampled(set, 1, *frame.edges_view);
    for (u32 i = 0; i < frame.deferred_views.size(); ++i) {
        write_storage(set, 2 + i, *frame.deferred_views[i]);
    }

    set = frame.descriptor_sets[Apply];
    for (u32 i = 0; i < frame.deferred_views.size(); ++i) {
        write_sampled(set, i, *frame.deferred_views[i]);
    }

    device.GetLogical().UpdateDescriptorSets(updates, {});
}

void CMAA2::ClearImages(Scheduler& scheduler) {
    if (m_images_ready) {
        return;
    }

    scheduler.Record([this](vk::CommandBuffer cmdbuf) {
        for (Frame& frame : m_frames) {
            ClearColorImage(cmdbuf, *frame.edges_image);
            for (vk::Image& image : frame.deferred_images) {
                ClearColorImage(cmdbuf, *image);
            }
            ClearColorImage(cmdbuf, *frame.output_image);
        }
    });
    scheduler.Finish();
    m_images_ready = true;
}

void CMAA2::Draw(const Device& device, Scheduler& scheduler, size_t image_index,
                 VkImage* inout_image, VkImageView* inout_image_view) {
    Frame& frame = m_frames[image_index];
    const VkImage input_image = *inout_image;
    const VkExtent2D extent = m_extent;
    const VkImage output_image = *frame.output_image;
    const VkImageView input_view = *inout_image_view;
    const VkFramebuffer framebuffer = *frame.framebuffer;
    std::array<VkImage, 4> deferred_images;
    for (size_t i = 0; i < deferred_images.size(); ++i) {
        deferred_images[i] = *frame.deferred_images[i];
    }
    const VkDescriptorSet edge_set = frame.descriptor_sets[EdgeDetection];
    const VkDescriptorSet process_set = frame.descriptor_sets[Process];
    const VkDescriptorSet apply_set = frame.descriptor_sets[Apply];

    ClearImages(scheduler);
    UpdateDescriptorSets(device, input_view, image_index);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([=, this](vk::CommandBuffer cmdbuf) {
        std::array<VkImageMemoryBarrier, 4> clear_barriers;
        for (size_t i = 0; i < deferred_images.size(); ++i) {
            clear_barriers[i] = MakeImageBarrier(
                deferred_images[i], VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        cmdbuf.PipelineBarrier(
            vk::PIPELINE_STAGE_GRAPHICS_COMPUTE, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, {}, {},
            vk::Span<VkImageMemoryBarrier>{clear_barriers.data(), clear_barriers.size()});
        for (const VkImage image : deferred_images) {
            cmdbuf.ClearColorImage(
                image, VK_IMAGE_LAYOUT_GENERAL, {},
                vk::Span<VkImageSubresourceRange>{COLOR_SUBRESOURCE_RANGE.data(),
                                                  COLOR_SUBRESOURCE_RANGE.size()});
        }

        const VkMemoryBarrier transfer_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, transfer_barrier);

        const VkMemoryBarrier compute_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, compute_barrier);

        TransitionImageLayout(cmdbuf, input_image, VK_IMAGE_LAYOUT_GENERAL);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *m_edge_pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE,
                                  *m_pipeline_layouts[EdgeDetection], 0, edge_set, {});
        cmdbuf.Dispatch(Common::DivCeil(extent.width, 28u), Common::DivCeil(extent.height, 28u), 1);

        const VkMemoryBarrier edge_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, edge_barrier);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *m_process_pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *m_pipeline_layouts[Process], 0,
                                  process_set, {});
        cmdbuf.Dispatch(Common::DivCeil(extent.width, 16u), Common::DivCeil(extent.height, 16u), 1);

        const VkMemoryBarrier apply_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            0, apply_barrier);
        BeginRenderPass(cmdbuf, *m_renderpass, framebuffer, extent);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *m_apply_pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *m_pipeline_layouts[Apply], 0,
                                  apply_set, {});
        cmdbuf.Draw(3, 1, 0, 0);
        cmdbuf.EndRenderPass();
        TransitionImageLayout(cmdbuf, output_image, VK_IMAGE_LAYOUT_GENERAL);
    });

    *inout_image = output_image;
    *inout_image_view = *frame.output_view;
}

} // namespace Vulkan
