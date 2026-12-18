// SPDX-FileCopyrightText: Copyright (c) 2018 Intel Corporation
// SPDX-FileCopyrightText: Copyright (c) 2021 Pascal Gilcher
// SPDX-License-Identifier: Apache-2.0
// Modified for Lichii's Vulkan presentation pipeline.

#pragma once

#include <array>
#include <vector>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/present/anti_alias_pass.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

class CMAA2 final : public AntiAliasPass {
public:
    explicit CMAA2(const Device& device, MemoryAllocator& allocator, size_t image_count,
                   VkExtent2D extent);
    ~CMAA2() override;

    void Draw(const Device& device, Scheduler& scheduler, size_t image_index, VkImage* inout_image,
              VkImageView* inout_image_view) override;

private:
    enum Stage : size_t {
        EdgeDetection,
        Process,
        Apply,
        MaxStage,
    };

    struct Frame {
        vk::DescriptorSets descriptor_sets{};
        vk::Image edges_image{};
        vk::ImageView edges_view{};
        std::array<vk::Image, 4> deferred_images{};
        std::array<vk::ImageView, 4> deferred_views{};
        vk::Image output_image{};
        vk::ImageView output_view{};
        vk::Framebuffer framebuffer{};
    };

    void CreateImages(const Device& device);
    void CreateRenderPasses(const Device& device);
    void CreateSampler(const Device& device);
    void CreateShaders(const Device& device);
    void CreateDescriptorPool(const Device& device);
    void CreateDescriptorSetLayouts(const Device& device);
    void CreateDescriptorSets(const Device& device);
    void CreatePipelineLayouts(const Device& device);
    void CreatePipelines(const Device& device);
    void UpdateDescriptorSets(const Device& device, VkImageView input_view, size_t image_index);
    void ClearImages(Scheduler& scheduler);

    MemoryAllocator& m_allocator;
    const VkExtent2D m_extent;
    const size_t m_image_count;
    vk::Sampler m_sampler{};
    vk::DescriptorPool m_descriptor_pool{};
    std::array<vk::DescriptorSetLayout, MaxStage> m_descriptor_set_layouts{};
    std::array<vk::PipelineLayout, MaxStage> m_pipeline_layouts{};
    vk::RenderPass m_renderpass{};
    vk::ShaderModule m_edge_shader{};
    vk::ShaderModule m_process_shader{};
    vk::ShaderModule m_vertex_shader{};
    vk::ShaderModule m_apply_shader{};
    vk::Pipeline m_edge_pipeline{};
    vk::Pipeline m_process_pipeline{};
    vk::Pipeline m_apply_pipeline{};
    std::vector<Frame> m_frames;
    bool m_images_ready{};
};

} // namespace Vulkan
