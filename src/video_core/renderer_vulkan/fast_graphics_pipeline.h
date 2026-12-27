// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include "common/scope_exit.h"
#include "common/thread_worker.h"
#include "video_core/renderer_vulkan/vk_pipeline_library.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

struct FastLinkedGraphicsPipeline {
    /// Cached vertex-input and fragment-output interface libraries (shared across pipelines).
    std::array<std::shared_ptr<const GplLibrary>, 2> interface_libraries;
    /// Cached pre-rasterization and fragment shader libraries (shared across pipelines).
    std::array<std::shared_ptr<const GplLibrary>, 2> shader_libraries;
    vk::Pipeline pipeline;
};

namespace Detail {

[[nodiscard]] inline bool HasDynamicState(const VkPipelineDynamicStateCreateInfo* dynamic_ci,
                                          VkDynamicState state) noexcept {
    if (!dynamic_ci || !dynamic_ci->pDynamicStates) {
        return false;
    }
    const auto* begin = dynamic_ci->pDynamicStates;
    const auto* end = begin + dynamic_ci->dynamicStateCount;
    return std::find(begin, end, state) != end;
}

inline void HashStageCreateInfo(GplKeyWriter& writer, const VkPipelineShaderStageCreateInfo& stage,
                                const u128& spirv_hash) {
    writer.Add(stage.flags);
    writer.Add(stage.stage);
    writer.Add(spirv_hash);
    u32 required_subgroup_size{};
    for (const auto* next = static_cast<const VkBaseInStructure*>(stage.pNext); next != nullptr;
         next = next->pNext) {
        if (next->sType ==
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT) {
            const auto* sg =
                reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT*>(
                    next);
            required_subgroup_size = sg->requiredSubgroupSize;
        }
    }
    writer.Add(required_subgroup_size);
}

[[nodiscard]] inline std::string MakePreRasterLibraryKey(const VkGraphicsPipelineCreateInfo& whole,
                                                         const VkPipelineRasterizationStateCreateInfo& raster,
                                                         const u128& vs_spirv_hash) {
    GplKeyWriter writer;
    writer.Add(static_cast<u32>(GplPart::PreRasterization));
    writer.Add(whole.flags);
    writer.Add(whole.layout);
    writer.Add(whole.renderPass);
    writer.Add(whole.subpass);
    HashStageCreateInfo(writer, whole.pStages[0], vs_spirv_hash);
    if (whole.pViewportState) {
        writer.Add(whole.pViewportState->viewportCount);
        writer.Add(whole.pViewportState->scissorCount);
        for (const auto* next = static_cast<const VkBaseInStructure*>(whole.pViewportState->pNext);
             next != nullptr; next = next->pNext) {
            writer.Add(next->sType);
            if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SWIZZLE_STATE_CREATE_INFO_NV) {
                const auto* sw =
                    reinterpret_cast<const VkPipelineViewportSwizzleStateCreateInfoNV*>(next);
                writer.Add(sw->viewportCount);
                for (u32 i = 0; i < sw->viewportCount; ++i) {
                    writer.Add(sw->pViewportSwizzles[i].x);
                    writer.Add(sw->pViewportSwizzles[i].y);
                    writer.Add(sw->pViewportSwizzles[i].z);
                    writer.Add(sw->pViewportSwizzles[i].w);
                }
            } else if (next->sType ==
                       VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT) {
                const auto* ndc =
                    reinterpret_cast<const VkPipelineViewportDepthClipControlCreateInfoEXT*>(next);
                writer.Add(ndc->negativeOneToOne);
            }
        }
    }
    writer.Add(raster.depthClampEnable);
    writer.Add(raster.rasterizerDiscardEnable);
    writer.Add(raster.polygonMode);
    writer.Add(raster.cullMode);
    writer.Add(raster.frontFace);
    writer.Add(raster.depthBiasEnable);
    writer.Add(raster.depthBiasConstantFactor);
    writer.Add(raster.depthBiasClamp);
    writer.Add(raster.depthBiasSlopeFactor);
    writer.Add(raster.lineWidth);
    bool dynamic_conservative_mode = false;
    bool dynamic_line_rasterization_mode = false;
    bool dynamic_line_stipple_enable = false;
    bool dynamic_line_stipple = false;
    if (whole.pDynamicState) {
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            switch (whole.pDynamicState->pDynamicStates[i]) {
            case VK_DYNAMIC_STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT:
                dynamic_conservative_mode = true;
                break;
            case VK_DYNAMIC_STATE_LINE_RASTERIZATION_MODE_EXT:
                dynamic_line_rasterization_mode = true;
                break;
            case VK_DYNAMIC_STATE_LINE_STIPPLE_ENABLE_EXT:
                dynamic_line_stipple_enable = true;
                break;
            case VK_DYNAMIC_STATE_LINE_STIPPLE_EXT:
                dynamic_line_stipple = true;
                break;
            default:
                break;
            }
        }
    }
    for (const auto* next = static_cast<const VkBaseInStructure*>(raster.pNext); next != nullptr;
         next = next->pNext) {
        writer.Add(next->sType);
        if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT) {
            const auto* line =
                reinterpret_cast<const VkPipelineRasterizationLineStateCreateInfoEXT*>(next);
            writer.Add(dynamic_line_rasterization_mode ? VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT
                                                       : line->lineRasterizationMode);
            writer.Add(dynamic_line_stipple_enable ? VkBool32{VK_FALSE} : line->stippledLineEnable);
            writer.Add(dynamic_line_stipple ? u32{0} : line->lineStippleFactor);
            writer.Add(dynamic_line_stipple ? u16{0} : line->lineStipplePattern);
        } else if (next->sType ==
                   VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT) {
            const auto* cons =
                reinterpret_cast<const VkPipelineRasterizationConservativeStateCreateInfoEXT*>(
                    next);
            writer.Add(dynamic_conservative_mode ? VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT
                                                 : cons->conservativeRasterizationMode);
            writer.Add(cons->extraPrimitiveOverestimationSize);
        } else if (next->sType ==
                   VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT) {
            const auto* pv =
                reinterpret_cast<const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT*>(
                    next);
            writer.Add(pv->provokingVertexMode);
        } else if (next->sType ==
                   VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT) {
            const auto* clip =
                reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT*>(next);
            writer.Add(clip->depthClipEnable);
        }
    }
    if (whole.pDynamicState) {
        writer.Add(whole.pDynamicState->dynamicStateCount);
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            writer.Add(whole.pDynamicState->pDynamicStates[i]);
        }
    }
    return writer.Data();
}

[[nodiscard]] inline std::string MakeFragmentLibraryKey(
    const VkGraphicsPipelineCreateInfo& whole,
    const VkPipelineMultisampleStateCreateInfo& multisample,
    const VkPipelineDepthStencilStateCreateInfo& depth, const u128& fs_spirv_hash) {
    GplKeyWriter writer;
    writer.Add(static_cast<u32>(GplPart::Fragment));
    writer.Add(whole.flags);
    writer.Add(whole.layout);
    writer.Add(whole.renderPass);
    writer.Add(whole.subpass);
    HashStageCreateInfo(writer, whole.pStages[1], fs_spirv_hash);
    writer.Add(multisample.rasterizationSamples);
    writer.Add(multisample.sampleShadingEnable);
    writer.Add(multisample.minSampleShading);
    writer.Add(multisample.alphaToCoverageEnable);
    writer.Add(multisample.alphaToOneEnable);
    writer.Add(depth.depthTestEnable);
    writer.Add(depth.depthWriteEnable);
    writer.Add(depth.depthCompareOp);
    writer.Add(depth.depthBoundsTestEnable);
    writer.Add(depth.stencilTestEnable);
    for (const VkStencilOpState& face : {depth.front, depth.back}) {
        writer.Add(face.failOp);
        writer.Add(face.passOp);
        writer.Add(face.depthFailOp);
        writer.Add(face.compareOp);
        writer.Add(face.compareMask);
        writer.Add(face.writeMask);
        writer.Add(face.reference);
    }
    writer.Add(depth.minDepthBounds);
    writer.Add(depth.maxDepthBounds);
    if (whole.pDynamicState) {
        writer.Add(whole.pDynamicState->dynamicStateCount);
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            writer.Add(whole.pDynamicState->pDynamicStates[i]);
        }
    }
    return writer.Data();
}

[[nodiscard]] inline std::string MakeVertexInputLibraryKey(
    const VkGraphicsPipelineCreateInfo& whole,
    const VkPipelineInputAssemblyStateCreateInfo& input_assembly) {
    GplKeyWriter writer;
    writer.Add(static_cast<u32>(GplPart::VertexInput));
    writer.Add(whole.flags);
    writer.Add(input_assembly.flags);
    writer.Add(input_assembly.topology);
    writer.Add(input_assembly.primitiveRestartEnable);
    const bool dynamic_vertex_input =
        HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT);
    const bool dynamic_stride =
        HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT);
    const bool has_vertex_input = whole.pVertexInputState != nullptr && !dynamic_vertex_input;
    writer.Add(has_vertex_input);
    if (has_vertex_input) {
        const auto& vi = *whole.pVertexInputState;
        writer.Add(vi.flags);
        writer.Add(vi.vertexBindingDescriptionCount);
        for (u32 i = 0; i < vi.vertexBindingDescriptionCount; ++i) {
            const auto& binding = vi.pVertexBindingDescriptions[i];
            writer.Add(binding.binding);
            writer.Add(dynamic_stride ? 0U : binding.stride);
            writer.Add(binding.inputRate);
        }
        writer.Add(vi.vertexAttributeDescriptionCount);
        for (u32 i = 0; i < vi.vertexAttributeDescriptionCount; ++i) {
            const auto& attr = vi.pVertexAttributeDescriptions[i];
            writer.Add(attr.location);
            writer.Add(attr.binding);
            writer.Add(attr.format);
            writer.Add(attr.offset);
        }
        for (const auto* next = static_cast<const VkBaseInStructure*>(vi.pNext); next != nullptr;
             next = next->pNext) {
            writer.Add(next->sType);
            if (next->sType ==
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT) {
                const auto* div =
                    reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfoEXT*>(next);
                writer.Add(div->vertexBindingDivisorCount);
                for (u32 i = 0; i < div->vertexBindingDivisorCount; ++i) {
                    writer.Add(div->pVertexBindingDivisors[i].binding);
                    writer.Add(div->pVertexBindingDivisors[i].divisor);
                }
            }
        }
    }
    if (whole.pDynamicState) {
        writer.Add(whole.pDynamicState->dynamicStateCount);
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            writer.Add(whole.pDynamicState->pDynamicStates[i]);
        }
    }
    return writer.Data();
}

[[nodiscard]] inline std::string MakeFragmentOutputLibraryKey(
    const VkGraphicsPipelineCreateInfo& whole,
    const VkPipelineMultisampleStateCreateInfo& multisample,
    const VkPipelineColorBlendStateCreateInfo* color_blend) {
    GplKeyWriter writer;
    writer.Add(static_cast<u32>(GplPart::FragmentOutput));
    writer.Add(whole.flags);
    writer.Add(whole.renderPass);
    writer.Add(whole.subpass);
    writer.Add(multisample.rasterizationSamples);
    writer.Add(multisample.sampleShadingEnable);
    writer.Add(multisample.minSampleShading);
    writer.Add(multisample.alphaToCoverageEnable);
    writer.Add(multisample.alphaToOneEnable);
    const bool has_sample_mask = multisample.pSampleMask != nullptr;
    writer.Add(has_sample_mask);
    if (has_sample_mask) {
        const u32 mask_words = (static_cast<u32>(multisample.rasterizationSamples) + 31U) / 32U;
        writer.Add(mask_words);
        for (u32 i = 0; i < mask_words; ++i) {
            writer.Add(multisample.pSampleMask[i]);
        }
    }
    const bool has_color_blend = color_blend != nullptr;
    writer.Add(has_color_blend);
    if (has_color_blend) {
        writer.Add(color_blend->flags);
        writer.Add(color_blend->logicOpEnable);
        writer.Add(color_blend->logicOp);
        writer.Add(color_blend->attachmentCount);
        for (u32 i = 0; i < color_blend->attachmentCount; ++i) {
            const auto& att = color_blend->pAttachments[i];
            writer.Add(att.blendEnable);
            writer.Add(att.srcColorBlendFactor);
            writer.Add(att.dstColorBlendFactor);
            writer.Add(att.colorBlendOp);
            writer.Add(att.srcAlphaBlendFactor);
            writer.Add(att.dstAlphaBlendFactor);
            writer.Add(att.alphaBlendOp);
            writer.Add(att.colorWriteMask);
        }
        for (float constant : color_blend->blendConstants) {
            writer.Add(constant);
        }
    }
    if (whole.pDynamicState) {
        writer.Add(whole.pDynamicState->dynamicStateCount);
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            writer.Add(whole.pDynamicState->pDynamicStates[i]);
        }
    }
    return writer.Data();
}

} // namespace Detail

[[nodiscard]] inline FastLinkedGraphicsPipeline BuildFastLinkedGraphicsPipeline(
    const vk::Device& device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& whole,
    Common::ThreadWorker& fragment_workers, GraphicsPipelineLibraryCache* library_cache = nullptr,
    const std::array<u128, 2>& stage_spirv_hashes = {},
    const std::array<u64, 2>& stage_shader_names = {}) {
    FastLinkedGraphicsPipeline result;
    const auto create = [&](const VkGraphicsPipelineCreateInfo& ci) {
        auto pipeline = device.CreateGraphicsPipeline(ci, cache);
        if (!pipeline) {
            throw vk::Exception{VK_ERROR_INITIALIZATION_FAILED};
        }
        return pipeline;
    };

    // Normalize static values of dynamic states so pipelines differing only in dynamic state
    // share the same cached shader libraries.
    auto rasterization = *whole.pRasterizationState;
    rasterization.rasterizerDiscardEnable = VK_FALSE;
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_CULL_MODE_EXT)) {
        rasterization.cullMode = VK_CULL_MODE_NONE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_FRONT_FACE_EXT)) {
        rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT)) {
        rasterization.depthBiasEnable = VK_FALSE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT)) {
        rasterization.depthClampEnable = VK_FALSE;
    }
    auto multisample = *whole.pMultisampleState;
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT)) {
        multisample.alphaToCoverageEnable = VK_FALSE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_ALPHA_TO_ONE_ENABLE_EXT)) {
        multisample.alphaToOneEnable = VK_FALSE;
    }
    auto depth_stencil = *whole.pDepthStencilState;
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_DEPTH_BOUNDS)) {
        depth_stencil.minDepthBounds = 0.0f;
        depth_stencil.maxDepthBounds = 0.0f;
    }
    auto input_assembly = *whole.pInputAssemblyState;
    if (Detail::HasDynamicState(whole.pDynamicState,
                                VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT)) {
        input_assembly.primitiveRestartEnable = VK_FALSE;
    }
    VkPipelineColorBlendStateCreateInfo color_blend{};
    std::vector<VkPipelineColorBlendAttachmentState> color_blend_attachments;
    const VkPipelineColorBlendStateCreateInfo* color_blend_ptr = nullptr;
    if (whole.pColorBlendState) {
        color_blend = *whole.pColorBlendState;
        if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT)) {
            color_blend.logicOpEnable = VK_FALSE;
        }
        if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_LOGIC_OP_EXT)) {
            color_blend.logicOp = VK_LOGIC_OP_COPY;
        }
        if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_BLEND_CONSTANTS)) {
            std::fill(std::begin(color_blend.blendConstants), std::end(color_blend.blendConstants),
                      0.0f);
        }
        const bool dynamic_blend_enable =
            Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT);
        const bool dynamic_blend_equation =
            Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT);
        const bool dynamic_write_mask =
            Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
        color_blend_attachments.assign(
            color_blend.pAttachments, color_blend.pAttachments + color_blend.attachmentCount);
        for (auto& att : color_blend_attachments) {
            if (dynamic_blend_enable) {
                att.blendEnable = VK_FALSE;
            }
            if (dynamic_blend_equation) {
                att.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
                att.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
                att.colorBlendOp = VK_BLEND_OP_ADD;
                att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                att.alphaBlendOp = VK_BLEND_OP_ADD;
            }
            if (dynamic_write_mask) {
                att.colorWriteMask = 0;
            }
        }
        color_blend.pAttachments = color_blend_attachments.data();
        color_blend_ptr = &color_blend;
    }

    const auto build_library = [&](VkGraphicsPipelineLibraryFlagBitsEXT subset) {
        const bool vertex_input =
            subset == VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
        const bool pre_raster =
            subset == VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
        const bool fragment = subset == VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
        const bool output =
            subset == VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        const VkGraphicsPipelineLibraryCreateInfoEXT library_ci{
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
            .flags = static_cast<VkGraphicsPipelineLibraryFlagsEXT>(subset),
        };
        return create({
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = &library_ci,
            .flags = whole.flags | VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
            .stageCount = pre_raster || fragment ? 1U : 0U,
            .pStages = pre_raster ? &whole.pStages[0] : fragment ? &whole.pStages[1] : nullptr,
            .pVertexInputState = vertex_input ? whole.pVertexInputState : nullptr,
            .pInputAssemblyState = vertex_input ? &input_assembly : nullptr,
            .pViewportState = pre_raster ? whole.pViewportState : nullptr,
            .pRasterizationState = pre_raster ? &rasterization : nullptr,
            .pMultisampleState = fragment || output ? &multisample : nullptr,
            .pDepthStencilState = fragment ? &depth_stencil : nullptr,
            .pColorBlendState = output ? color_blend_ptr : nullptr,
            .pDynamicState = whole.pDynamicState,
            .layout = pre_raster || fragment ? whole.layout : VK_NULL_HANDLE,
            .renderPass = vertex_input ? VK_NULL_HANDLE : whole.renderPass,
            .subpass = vertex_input ? 0U : whole.subpass,
        });
    };

    const auto get_pre_raster = [&]() -> std::shared_ptr<const GplLibrary> {
        if (!library_cache) {
            return std::make_shared<const GplLibrary>(
                GplLibrary{build_library(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT)});
        }
        const std::string key =
            Detail::MakePreRasterLibraryKey(whole, rasterization, stage_spirv_hashes[0]);
        return library_cache->GetOrCreate(
            GplPart::PreRasterization, key,
            [&] {
                return GplLibrary{
                    build_library(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT)};
            },
            stage_shader_names[0]);
    };

    const auto get_fragment = [&]() -> std::shared_ptr<const GplLibrary> {
        if (!library_cache) {
            return std::make_shared<const GplLibrary>(
                GplLibrary{build_library(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)});
        }
        const std::string key =
            Detail::MakeFragmentLibraryKey(whole, multisample, depth_stencil, stage_spirv_hashes[1]);
        return library_cache->GetOrCreate(
            GplPart::Fragment, key,
            [&] {
                return GplLibrary{
                    build_library(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)};
            },
            stage_shader_names[1]);
    };

    const auto get_vertex_input = [&]() -> std::shared_ptr<const GplLibrary> {
        if (!library_cache) {
            return std::make_shared<const GplLibrary>(
                GplLibrary{build_library(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT)});
        }
        const std::string key = Detail::MakeVertexInputLibraryKey(whole, input_assembly);
        return library_cache->GetOrCreate(
            GplPart::VertexInput, key,
            [&] {
                return GplLibrary{
                    build_library(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT)};
            },
            0ULL);
    };

    const auto get_fragment_output = [&]() -> std::shared_ptr<const GplLibrary> {
        if (!library_cache) {
            return std::make_shared<const GplLibrary>(GplLibrary{
                build_library(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)});
        }
        const std::string key =
            Detail::MakeFragmentOutputLibraryKey(whole, multisample, color_blend_ptr);
        return library_cache->GetOrCreate(
            GplPart::FragmentOutput, key,
            [&] {
                return GplLibrary{
                    build_library(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)};
            },
            0ULL);
    };

    result.interface_libraries[0] = get_vertex_input();
    auto task = std::make_shared<std::packaged_task<std::shared_ptr<const GplLibrary>()>>(
        get_fragment);
    auto fragment = task->get_future();
    if (!fragment_workers.TryQueueWork([task] { (*task)(); })) {
        fragment = {};
    }
    SCOPE_EXIT {
        if (fragment.valid()) {
            fragment.wait();
        }
    };
    result.shader_libraries[0] = get_pre_raster();
    result.shader_libraries[1] = fragment.valid() ? fragment.get() : get_fragment();
    result.interface_libraries[1] = get_fragment_output();
    if (!result.interface_libraries[0] || !result.interface_libraries[1] ||
        !result.shader_libraries[0] || !result.shader_libraries[1]) {
        throw vk::Exception{VK_ERROR_INITIALIZATION_FAILED};
    }

    const std::array handles{
        *result.interface_libraries[0]->pipeline,
        *result.shader_libraries[0]->pipeline,
        *result.shader_libraries[1]->pipeline,
        *result.interface_libraries[1]->pipeline,
    };
    const VkPipelineLibraryCreateInfoKHR link_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
        .libraryCount = static_cast<u32>(handles.size()),
        .pLibraries = handles.data(),
    };
    const auto link_begin = std::chrono::steady_clock::now();
    result.pipeline = create({
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &link_ci,
        .flags = whole.flags,
        .layout = whole.layout,
        .renderPass = whole.renderPass,
        .subpass = whole.subpass,
    });
    if (library_cache) {
        library_cache->RecordLink(std::chrono::steady_clock::now() - link_begin);
    }
    return result;
}

} // namespace Vulkan
