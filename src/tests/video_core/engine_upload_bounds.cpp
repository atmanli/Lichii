// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/engines/engine_upload.h"
#include "video_core/textures/decoders.h"

// Guest register fields are full u32 values. The staging-size math behind inline
// uploads must not wrap to less than the copy loop walks.

TEST_CASE("CalculateSize does not wrap large linear surfaces", "[video_core][engine_upload]") {
    // 65536 x 65536 RGBA8: 16 GiB. Wraps to 0 when the product stays in u32.
    const std::size_t size = Tegra::Texture::CalculateSize(false, 4, 0x10000, 0x10000, 1, 0, 0);
    REQUIRE(size == std::size_t{1} << 34);
}

TEST_CASE("CalculateSize does not wrap large tiled surfaces", "[video_core][engine_upload]") {
    // Tiled path: aligned_width 0x40000 (0x10000 texels x 4 bpp) times aligned_height
    // 0x10000 times depth 1 is 16 GiB. Wraps to 0 when the product stays in u32.
    const std::size_t size =
        Tegra::Texture::CalculateSize(true, 4, 0x10000, 0x10000, 1, 0, 0);
    REQUIRE(size == std::size_t{1} << 34);
}

TEST_CASE("CalculateSize keeps small surfaces unchanged", "[video_core][engine_upload]") {
    REQUIRE(Tegra::Texture::CalculateSize(false, 4, 64, 64, 1, 0, 0) == 64 * 64 * 4);
    // 128 x 128 RGBA8 tiled: aligned to a 64-byte GOB row pitch and 8-row GOB column.
    REQUIRE(Tegra::Texture::CalculateSize(true, 4, 128, 128, 1, 0, 0) == 512 * 128);
}

TEST_CASE("UploadedRange reports an unwrapped swizzled span", "[video_core][engine_upload]") {
    Tegra::Engines::Upload::Registers regs{};
    regs.dest.width = 0x10000;
    regs.dest.height = 0x10000;
    regs.dest.depth = 1;
    regs.line_length_in = 1; // odd: keeps the bpp fold from shrinking the surface
    const auto range = Tegra::Engines::Upload::UploadedRange(regs, false);
    // 65536 x 65536 x 1 bpp tiled: aligned 0x10000 by 0x10000 by 1 is 4 GiB. Wraps to 0
    // when the product stays in u32.
    REQUIRE(range.size == std::size_t{1} << 32);
}

TEST_CASE("UploadedRange of an empty linear upload is empty", "[video_core][engine_upload]") {
    Tegra::Engines::Upload::Registers regs{};
    regs.line_length_in = 0;
    regs.line_count = 7;
    const auto range = Tegra::Engines::Upload::UploadedRange(regs, true);
    REQUIRE(range.size == 0);
}
