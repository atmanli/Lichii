// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"

namespace {

using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCore::Surface::PixelFormat;

ImageInfo MakeInfo(ImageType type, PixelFormat format, u32 width, u32 height, u32 depth,
                   s32 levels, s32 layers) {
    ImageInfo info{};
    info.type = type;
    info.format = format;
    info.size = VideoCommon::Extent3D{width, height, depth};
    info.resources.levels = levels;
    info.resources.layers = layers;
    if (type != ImageType::Linear) {
        info.block = VideoCommon::Extent3D{0, 0, 0};
        info.tile_width_spacing = 0;
    }
    return info;
}

} // namespace

// Guest texture descriptors carry dimensions up to 65536x65536x16384 with thousands of
// layers. Every byte extent derived from them used to be computed in u32 and wrapped:
// the image was tracked and staged at a fraction of its real size while the unswizzle
// loops walked the full extent. The calculators now return the true 64-bit sizes and
// images past the host's u32 addressing domain are rejected by IsImageSizeSupported.

TEST_CASE("Texture cache sizes: buffer texture guest size does not wrap", "[video_core]") {
    // 2^28 texels x 16 bytes = exactly 4 GiB; the u32 product wrapped to 0.
    const auto info = MakeInfo(ImageType::Buffer, PixelFormat::R32G32B32A32_UINT, 0x10000000,
                               1, 1, 1, 1);
    REQUIRE(VideoCommon::CalculateGuestSizeInBytes(info) == (u64{1} << 32));
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(info) == (u64{1} << 32));
}

TEST_CASE("Texture cache sizes: 65536x65536 block-linear footprint does not wrap",
          "[video_core]") {
    const auto info = MakeInfo(ImageType::e2D, PixelFormat::R32G32B32A32_UINT, 65536, 65536,
                               1, 1, 1);
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(info) == (u64{1} << 36));
    REQUIRE(VideoCommon::CalculateGuestSizeInBytes(info) >= (u64{1} << 36));
    REQUIRE_FALSE(VideoCommon::IsImageSizeSupported(info));
}

TEST_CASE("Texture cache sizes: large 3D footprint does not wrap", "[video_core]") {
    const auto info = MakeInfo(ImageType::e3D, PixelFormat::R8_UNORM, 2048, 2048, 2048, 1, 1);
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(info) == (u64{1} << 33));
    REQUIRE_FALSE(VideoCommon::IsImageSizeSupported(info));
}

TEST_CASE("Texture cache sizes: multi-layer total does not wrap", "[video_core]") {
    const auto info = MakeInfo(ImageType::e2D, PixelFormat::A8B8G8R8_UNORM, 16384, 16384, 1,
                               1, 5);
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(info) == (u64{5} << 30));
    REQUIRE_FALSE(VideoCommon::IsImageSizeSupported(info));
}

TEST_CASE("Texture cache sizes: ASTC recompressed footprint does not wrap", "[video_core]") {
    const auto info = MakeInfo(ImageType::e2D, PixelFormat::ASTC_2D_4X4_UNORM, 65536, 65536,
                               1, 1, 1);
    // 16384x16384 16-byte blocks; the plane-dim product alone is 2^32.
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(info) == (u64{1} << 32));
    // Recompression setting dependent: BC3 65540^2, BC1 half of that, uncompressed generic
    // path NumBlocksPerLayer x 4 converted bytes. All exceed the wrapped u32 residue 524304.
    const u64 converted = VideoCommon::CalculateConvertedSizeBytes(info);
    REQUIRE((converted == u64{65540} * 65540 || converted == u64{65540} * 65540 / 2 ||
             converted == (u64{1} << 34)));
    REQUIRE_FALSE(VideoCommon::IsImageSizeSupported(info));
}

TEST_CASE("Texture cache sizes: u32-domain boundary", "[video_core]") {
    // 32768x32768 RGBA8 = exactly 4 GiB: past the u32 domain, rejected.
    const auto over = MakeInfo(ImageType::e2D, PixelFormat::A8B8G8R8_UNORM, 32768, 32768, 1,
                               1, 1);
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(over) == (u64{1} << 32));
    REQUIRE_FALSE(VideoCommon::IsImageSizeSupported(over));

    // 32768x16384 RGBA8 = 2 GiB: fits, accepted.
    const auto fits = MakeInfo(ImageType::e2D, PixelFormat::A8B8G8R8_UNORM, 32768, 16384, 1,
                               1, 1);
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(fits) == (u64{1} << 31));
    REQUIRE(VideoCommon::IsImageSizeSupported(fits));
}

TEST_CASE("Texture cache sizes: ordinary images stay exact and accepted", "[video_core]") {
    const auto hd = MakeInfo(ImageType::e2D, PixelFormat::A8B8G8R8_UNORM, 1920, 1080, 1, 1, 1);
    REQUIRE(VideoCommon::CalculateUnswizzledSizeBytes(hd) == 1920ULL * 1080 * 4);
    REQUIRE(VideoCommon::IsImageSizeSupported(hd));

    const auto maxwell = MakeInfo(ImageType::e2D, PixelFormat::BC3_UNORM, 4096, 4096, 1, 1, 1);
    REQUIRE(VideoCommon::IsImageSizeSupported(maxwell));
}
