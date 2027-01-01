// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/fixed_pipeline_state.h"

// After the engine's headers: X11's, which come with Vulkan's, define Success as a macro.
#include "video_core/renderer_vulkan/fast_graphics_pipeline.h"

namespace {

using Vulkan::Maxwell;
using GeometryClip = Maxwell::ViewportClipControl::GeometryClip;

/// Calls check(regs, clips, clamps) for each geometry clip mode with each of the depth range bits.
template <typename Check>
void ForEachClipControl(Check&& check) {
    auto regs = std::make_unique<Maxwell>();
    auto& control = regs->viewport_clip_control;
    for (u32 mode = 0; mode < 7; ++mode) {
        const auto clip = static_cast<GeometryClip>(mode);
        const bool clips = clip == GeometryClip::Passthrough || clip == GeometryClip::FrustumXYZ ||
                           clip == GeometryClip::FrustumZ;
        for (u32 bits = 0; bits < 8; ++bits) {
            const bool zero_to_one = (bits & 4) != 0;
            const bool pixels = (bits & 3) != 0;
            control.geometry_clip.Assign(clip);
            control.depth_0_to_1.Assign(zero_to_one ? 1 : 0);
            control.pixel_min_z.Assign(bits & 1);
            control.pixel_max_z.Assign((bits >> 1) & 1);
            CAPTURE(mode, bits);
            check(*regs, clips, !clips || (pixels && !zero_to_one));
        }
    }
}

/// The key of the pre-rasterization library of a pipeline that differs only in `depth_clip`.
std::string LibraryKey(VkBool32 depth_clip) {
    const VkPipelineRasterizationDepthClipStateCreateInfoEXT clip{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT,
        .pNext = nullptr,
        .flags = 0,
        .depthClipEnable = depth_clip,
    };
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.pNext = &clip;
    VkPipelineShaderStageCreateInfo stage{};
    stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
    VkGraphicsPipelineCreateInfo whole{};
    whole.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    whole.stageCount = 1;
    whole.pStages = &stage;
    const std::array<u128, 1> hashes{};
    return Vulkan::Detail::MakePreRasterLibraryKey(whole, raster, 1, hashes);
}

} // Anonymous namespace

TEST_CASE("Pipelines that differ in depth clipping don't share a library",
          "[video_core][depth_clip]") {
    CHECK(LibraryKey(VK_TRUE) == LibraryKey(VK_TRUE));
    CHECK(LibraryKey(VK_TRUE) != LibraryKey(VK_FALSE));
}

TEST_CASE("Depth clipping and clamping follow their own registers where the host separates them",
          "[video_core][depth_clip]") {
    ForEachClipControl([](const Maxwell& regs, bool clips, bool clamps) {
        const auto depth = Vulkan::MaxwellDepthClampClip(regs, true);
        CHECK(depth.clip == clips);
        CHECK(depth.clamp == clamps);
    });
}

TEST_CASE("Depth clamping follows the geometry clip mode where the host ties them",
          "[video_core][depth_clip]") {
    ForEachClipControl([](const Maxwell& regs, bool clips, bool) {
        const auto depth = Vulkan::MaxwellDepthClampClip(regs, false);
        CHECK(depth.clip == clips);
        CHECK(depth.clamp == !clips);
    });
}

TEST_CASE("The pipeline key has what the host doesn't set dynamically of depth clip and clamp",
          "[video_core][depth_clip]") {
    ForEachClipControl([](const Maxwell& regs, bool clips, bool clamps) {
        for (const bool separate : {false, true}) {
            for (const bool dynamic_clamp : {false, true}) {
                CAPTURE(separate, dynamic_clamp);
                Vulkan::DynamicFeatures features{};
                features.has_depth_clip_enable = separate;
                features.has_dynamic_state3_depth_clamp_enable = dynamic_clamp;
                Vulkan::FixedPipelineState::DynamicState state;
                std::memset(&state, 0, sizeof(state));
                state.Refresh3(regs, features);
                const bool clamp = separate ? clamps : !clips;
                CHECK((state.depth_clamp_disabled != 0) == (!dynamic_clamp && !clamp));
                CHECK((state.depth_clip_disabled != 0) == (separate && !clips));
            }
        }
    });
}

TEST_CASE("Only a far plane draw that the viewport leaves there goes unclipped",
          "[video_core][depth_clip]") {
    using Swizzle = Maxwell::ViewportSwizzle;
    for (u32 z = 0; z < 8; ++z) {
        for (u32 w = 0; w < 8; ++w) {
            decltype(Maxwell::ViewportTransform::swizzle) swizzle{.raw = 0};
            // Neither moves the depth.
            swizzle.x.Assign(Swizzle::NegativeY);
            swizzle.y.Assign(Swizzle::PositiveX);
            swizzle.z.Assign(static_cast<Swizzle>(z));
            swizzle.w.Assign(static_cast<Swizzle>(w));
            const bool keeps = swizzle.z == Swizzle::PositiveZ && swizzle.w == Swizzle::PositiveW;
            CAPTURE(z, w);
            CHECK(Vulkan::SwizzleKeepsDepth(swizzle.raw) == keeps);
            CHECK(Vulkan::PipelineClipsDepth(true, true, swizzle.raw) == !keeps);
            CHECK(Vulkan::PipelineClipsDepth(true, false, swizzle.raw));
            CHECK_FALSE(Vulkan::PipelineClipsDepth(false, true, swizzle.raw));
            CHECK_FALSE(Vulkan::PipelineClipsDepth(false, false, swizzle.raw));
        }
    }
}

TEST_CASE("A far plane draw that goes unclipped is clamped", "[video_core][depth_clip]") {
    using Swizzle = Maxwell::ViewportSwizzle;
    for (u32 z = 0; z < 8; ++z) {
        for (u32 w = 0; w < 8; ++w) {
            decltype(Maxwell::ViewportTransform::swizzle) swizzle{.raw = 0};
            swizzle.z.Assign(static_cast<Swizzle>(z));
            swizzle.w.Assign(static_cast<Swizzle>(w));
            const bool keeps = Vulkan::SwizzleKeepsDepth(swizzle.raw);
            for (const bool offset : {false, true}) {
                CAPTURE(z, w, offset);
                // The pipeline doesn't clip it, whether the game has a polygon offset or not.
                CHECK(Vulkan::ClampsFarPlaneDraw(true, swizzle.raw, offset, true) ==
                      !Vulkan::PipelineClipsDepth(true, true, swizzle.raw));
                // Where clamping stops the clipping, the game's own offset leaves it clipped.
                CHECK(Vulkan::ClampsFarPlaneDraw(true, swizzle.raw, offset, false) ==
                      (keeps && !offset));
                CHECK_FALSE(Vulkan::ClampsFarPlaneDraw(false, swizzle.raw, offset, true));
                CHECK_FALSE(Vulkan::ClampsFarPlaneDraw(false, swizzle.raw, offset, false));
            }
        }
    }
}
