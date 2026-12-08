// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/textures/decoders.h"

namespace {

using namespace Tegra::Texture;

constexpr u8 Sentinel = 0xA5;

// Buffers are exactly the size the surface needs, so a copy past either end is an
// out-of-bounds access that ASan reports. The bad rectangles below come from guest registers.
struct Surface {
    u32 bpp = 4;
    u32 width = 64;
    u32 height = 32;
    u32 depth = 1;
    u32 block_height = 1;
    u32 block_depth = 0;

    size_t SwizzledSize() const {
        return CalculateSize(true, bpp, width, height, depth, block_height, block_depth);
    }
    size_t LinearSize() const {
        return size_t{bpp} * width * height * depth;
    }
};

bool Untouched(const std::vector<u8>& buffer) {
    return std::all_of(buffer.begin(), buffer.end(), [](u8 byte) { return byte == Sentinel; });
}

} // namespace

TEST_CASE("Subrect copies round trip a rectangle inside the surface", "[video_core]") {
    const Surface s;
    std::vector<u8> linear(s.LinearSize());
    for (size_t i = 0; i < linear.size(); ++i) {
        linear[i] = static_cast<u8>(i * 7 + 1);
    }
    std::vector<u8> swizzled(s.SwizzledSize(), Sentinel);
    SwizzleSubrect(swizzled, linear, s.bpp, s.width, s.height, s.depth, 8, 4, 16, 12,
                   s.block_height, s.block_depth, s.width * s.bpp);

    std::vector<u8> back(s.LinearSize(), Sentinel);
    UnswizzleSubrect(back, swizzled, s.bpp, s.width, s.height, s.depth, 8, 4, 16, 12,
                     s.block_height, s.block_depth, s.width * s.bpp);
    for (u32 line = 0; line < 12; ++line) {
        for (u32 byte = 0; byte < 16 * s.bpp; ++byte) {
            const size_t index = size_t{line} * s.width * s.bpp + byte;
            REQUIRE(back[index] == linear[index]);
        }
    }
}

TEST_CASE("Subrect copies skip rectangles that leave the surface", "[video_core]") {
    const Surface s;
    const u32 pitch = s.width * s.bpp;
    const auto swizzle = [&](u32 x, u32 y, u32 w, u32 lines, size_t swizzled_size,
                             size_t linear_size, const Surface& surface) {
        std::vector<u8> linear(linear_size, 1);
        std::vector<u8> swizzled(swizzled_size, Sentinel);
        SwizzleSubrect(swizzled, linear, surface.bpp, surface.width, surface.height,
                       surface.depth, x, y, w, lines, surface.block_height, surface.block_depth,
                       surface.width * surface.bpp);
        return Untouched(swizzled);
    };

    SECTION("origin_y past the height wraps height - origin_y") {
        REQUIRE(swizzle(0, s.height + 8, 16, 8, s.SwizzledSize(), s.LinearSize(), s));
        REQUIRE(swizzle(0, 0xFFFFFFF0u, 16, 8, s.SwizzledSize(), s.LinearSize(), s));
    }
    SECTION("rectangle wider than the surface") {
        REQUIRE(swizzle(s.width - 4, 0, 64, 8, s.SwizzledSize(), s.LinearSize(), s));
        REQUIRE(swizzle(0xFFFFFFF0u, 0, 64, 8, s.SwizzledSize(), s.LinearSize(), s));
    }
    SECTION("swizzled buffer smaller than the surface") {
        REQUIRE(swizzle(0, 0, 16, 8, s.SwizzledSize() / 4, s.LinearSize(), s));
    }
    SECTION("more lines than the linear buffer holds") {
        Surface deep = s;
        deep.depth = 4;
        REQUIRE(swizzle(0, 0, 64, 1000, deep.SwizzledSize(), pitch * 4, deep));
    }

    SECTION("unswizzle writes nothing for the same rectangles") {
        std::vector<u8> swizzled(s.SwizzledSize(), 3);
        std::vector<u8> linear(s.LinearSize(), Sentinel);
        UnswizzleSubrect(linear, swizzled, s.bpp, s.width, s.height, s.depth, 0, s.height + 8, 16,
                         8, s.block_height, s.block_depth, pitch);
        UnswizzleSubrect(linear, swizzled, s.bpp, s.width, s.height, s.depth, s.width - 4, 0, 64,
                         8, s.block_height, s.block_depth, pitch);
        std::vector<u8> small(pitch, Sentinel);
        UnswizzleSubrect(small, swizzled, s.bpp, s.width, s.height, s.depth, 0, 0, 64, 8,
                         s.block_height, s.block_depth, pitch);
        REQUIRE(Untouched(linear));
        REQUIRE(Untouched(small));
    }
}
