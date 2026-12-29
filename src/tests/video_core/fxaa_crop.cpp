// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>
#include <limits>
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_vulkan/present/fxaa_crop.h"

using Vulkan::FxaaCropInput;
using Vulkan::GetFxaaCrop;

TEST_CASE("FXAA crop bounds include EASU halo", "[video_core][present]") {
    FxaaCropInput in{true, false, false, true, true, false, false, false, true,
                     3840, 2160, 3840, 2160, 0, 0, .5f, .5f};
    auto area = GetFxaaCrop(in);
    REQUIRE(area);
    REQUIRE(area->width == 1924);
    REQUIRE(area->height == 1084);
    in.width *= 2; in.height *= 2; in.source_width *= 2; in.source_height *= 2;
    area = GetFxaaCrop(in);
    REQUIRE(area);
    REQUIRE(area->width == 3844);
    REQUIRE(area->height == 2164);
    for (float crop : {.0001f, .25f, .5f, .999f}) {
        in.right = crop; in.bottom = crop;
        area = GetFxaaCrop(in);
        if (!area) continue;
        for (int output : {1, 720, 2160}) {
            const auto last = [output, crop](uint32_t size) {
                return static_cast<int>(std::floor((output - .5) * crop * size / output - .5)) + 2;
            };
            REQUIRE(last(in.width) < static_cast<int>(area->width));
            REQUIRE(last(in.height) < static_cast<int>(area->height));
        }
    }
}

TEST_CASE("FXAA crop rejects unsupported inputs", "[video_core][present]") {
    const FxaaCropInput base{true, false, false, true, true, false, false, false, true,
                             3840, 2160, 3840, 2160, 0, 0, .5f, .5f};
    REQUIRE(GetFxaaCrop(base));
    for (auto member : {&FxaaCropInput::fsr_soft, &FxaaCropInput::applet,
                        &FxaaCropInput::post_process, &FxaaCropInput::accelerated,
                        &FxaaCropInput::native_tiling, &FxaaCropInput::transformed,
                        &FxaaCropInput::frame_gen, &FxaaCropInput::hdr_convert,
                        &FxaaCropInput::opaque}) {
        auto in = base; in.*member = !(in.*member); REQUIRE_FALSE(GetFxaaCrop(in));
    }
    auto in = base; in.source_width--; REQUIRE_FALSE(GetFxaaCrop(in));
    in = base; in.source_height--; REQUIRE_FALSE(GetFxaaCrop(in));
    in = base; in.width = in.source_width = 0; REQUIRE_FALSE(GetFxaaCrop(in));
    in = base; in.left = .1f; REQUIRE_FALSE(GetFxaaCrop(in));
    in = base; in.top = .1f; REQUIRE_FALSE(GetFxaaCrop(in));
    for (float bad : {0.f, -1.f, 1.f, 2.f, std::numeric_limits<float>::infinity(),
                      std::numeric_limits<float>::quiet_NaN()}) {
        in = base; in.right = bad; REQUIRE_FALSE(GetFxaaCrop(in));
        in = base; in.bottom = bad; REQUIRE_FALSE(GetFxaaCrop(in));
    }
    in = base; in.width = in.source_width = 4; in.height = in.source_height = 4;
    REQUIRE_FALSE(GetFxaaCrop(in));
}
