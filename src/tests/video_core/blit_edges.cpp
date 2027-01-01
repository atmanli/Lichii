// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/sw_blitter/blitter.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/pte_kind.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/textures/decoders.h"

namespace {
using Tegra::Engines::Fermi2D;

using Format = Tegra::RenderTargetFormat;

constexpr u32 Height = 20;
constexpr u32 Width = 40;
/// A pitch line has some pixels more than the width.
constexpr u32 PitchPixels = 48;

/// Two surfaces with memory before and after them. The pages aren't next to each other, and the
/// surfaces start near the end of one, so that a blit from their first lines works in buffers.
struct BlitFixture {
    static constexpr GPUVAddr Source = 0x100000;
    static constexpr GPUVAddr Destination = 0x200000;
    static constexpr u32 PageSize = 0x1000;
    static constexpr u32 Pages = 8;
    static constexpr size_t MemorySize = PageSize * Pages;
    /// Where the surface starts in the memory
    static constexpr size_t Offset = 0x1e00;

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::optional<Tegra::MemoryManager> memory;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};

    BlitFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        u8* const bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, 0x40000);
        for (u64 page = 0; page < 64; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, 0x40000, asid);
        memory.emplace(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        for (u32 page = 0; page < Pages; ++page) {
            const u64 from_the_end = 2 * (Pages - 1 - page) * PageSize;
            memory->Map(Source + page * PageSize, 0x10000 + from_the_end, PageSize,
                        Tegra::PTEKind::PITCH, false);
            memory->Map(Destination + page * PageSize, 0x20000 + from_the_end, PageSize,
                        Tegra::PTEKind::PITCH, false);
        }
    }
    ~BlitFixture() {
        memory.reset();
        device.Unmap(0x10000, 0x40000);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    std::vector<u8> Read(GPUVAddr address) {
        std::vector<u8> bytes(MemorySize);
        memory->ReadBlockUnsafe(address, bytes.data(), bytes.size());
        return bytes;
    }
    void Write(GPUVAddr address, std::span<const u8> bytes) {
        memory->WriteBlockUnsafe(address, bytes.data(), bytes.size());
    }
    bool Blit(Fermi2D::Surface source, Fermi2D::Surface destination, Fermi2D::Config config,
              std::pair<GPUVAddr, size_t>* native = nullptr) {
        source.addr_lower = static_cast<u32>(Source + Offset);
        destination.addr_lower = static_cast<u32>(Destination + Offset);
        Tegra::Engines::Blitter::SoftwareBlitEngine blitter{*memory};
        return blitter.Blit(source, destination, config, native);
    }
};

u32 PixelBytes(const Fermi2D::Surface& surface) {
    return VideoCore::Surface::BytesPerBlock(
        VideoCore::Surface::PixelFormatFromRenderTargetFormat(surface.format));
}

Fermi2D::Surface MakeSurface(bool block_linear, Format format = Format::A8B8G8R8_UNORM) {
    Fermi2D::Surface surface{};
    surface.format = format;
    surface.linear =
        block_linear ? Fermi2D::MemoryLayout::BlockLinear : Fermi2D::MemoryLayout::Pitch;
    surface.depth = 1;
    surface.width = Width;
    surface.height = Height;
    surface.pitch = PitchPixels * PixelBytes(surface);
    return surface;
}

struct Rect {
    s32 x, y, width, height;
};

Fermi2D::Config MakeConfig(const Rect& source, const Rect& destination) {
    return {
        .operation = Fermi2D::Operation::SrcCopy,
        .filter = Fermi2D::Filter::Point,
        .must_accelerate = false,
        .dst_x0 = destination.x,
        .dst_y0 = destination.y,
        .dst_x1 = destination.x + destination.width,
        .dst_y1 = destination.y + destination.height,
        .src_x0 = source.x,
        .src_y0 = source.y,
        .src_x1 = source.x + source.width,
        .src_y1 = source.y + source.height,
    };
}

/// Bytes that differ between the two surfaces, and between neighbouring pixels and lines
std::vector<u8> Pattern(u32 seed) {
    std::vector<u8> bytes(BlitFixture::MemorySize);
    for (size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<u8>((i * 31 + i / 192 * 7 + seed * 113) % 251);
    }
    return bytes;
}

/// The pixels a surface has in a line, and all of its first slice, line after line
u32 RowPixels(const Fermi2D::Surface& surface) {
    return surface.linear == Fermi2D::MemoryLayout::BlockLinear
               ? surface.width
               : surface.pitch / PixelBytes(surface);
}
std::vector<u8> Pixels(std::span<const u8> memory, const Fermi2D::Surface& surface) {
    const size_t row = size_t{RowPixels(surface)} * PixelBytes(surface);
    std::vector<u8> pixels(row * surface.height);
    memory = memory.subspan(BlitFixture::Offset);
    if (surface.linear == Fermi2D::MemoryLayout::BlockLinear) {
        Tegra::Texture::UnswizzleTexture(pixels, memory, PixelBytes(surface), surface.width,
                                         surface.height, 1, surface.block_height,
                                         surface.block_depth);
    } else {
        for (u32 y = 0; y < surface.height; ++y) {
            std::ranges::copy(memory.subspan(y * size_t{surface.pitch}, row),
                              pixels.begin() + static_cast<std::ptrdiff_t>(y * row));
        }
    }
    return pixels;
}

/// The pixel of a source that a blit reads for the one `index` pixels after its start
s64 SourceOf(s64 index, s64 source, s64 source_extent, s64 extent) {
    return source + index * source_extent / extent;
}

/// The destination's memory after a blit whose pixels outside the source are the nearest ones
/// inside, and whose pixels outside the destination are dropped. Both have the same format.
std::vector<u8> Expected(const Fermi2D::Surface& source, std::span<const u8> source_memory,
                         const Fermi2D::Surface& destination, std::vector<u8> memory,
                         const Rect& from, const Rect& to) {
    const std::vector<u8> read = Pixels(source_memory, source);
    std::vector<u8> written = Pixels(memory, destination);
    const s64 bytes = PixelBytes(source);
    const s64 read_row = RowPixels(source);
    const s64 row = RowPixels(destination);
    for (s64 y = 0; y < s64{destination.height}; ++y) {
        for (s64 x = 0; x < row; ++x) {
            const s64 index_x = x - to.x;
            const s64 index_y = y - to.y;
            if (index_x < 0 || index_x >= to.width || index_y < 0 || index_y >= to.height) {
                continue;
            }
            const s64 read_x =
                std::clamp(SourceOf(index_x, from.x, from.width, to.width), s64{0}, read_row - 1);
            const s64 read_y = std::clamp(SourceOf(index_y, from.y, from.height, to.height), s64{0},
                                          s64{source.height} - 1);
            std::memcpy(&written[static_cast<size_t>((y * row + x) * bytes)],
                        &read[static_cast<size_t>((read_y * read_row + read_x) * bytes)],
                        static_cast<size_t>(bytes));
        }
    }
    const std::span<u8> surface = std::span{memory}.subspan(BlitFixture::Offset);
    if (destination.linear == Fermi2D::MemoryLayout::BlockLinear) {
        // Of a volume, only the first slice: the others go back as they were.
        const u32 slices = (std::max)(destination.depth, 1U);
        std::vector<u8> all(written.size() * slices);
        Tegra::Texture::UnswizzleTexture(all, surface, PixelBytes(destination), destination.width,
                                         destination.height, slices, destination.block_height,
                                         destination.block_depth);
        std::ranges::copy(written, all.begin());
        Tegra::Texture::SwizzleTexture(surface, all, PixelBytes(destination), destination.width,
                                       destination.height, slices, destination.block_height,
                                       destination.block_depth);
    } else {
        for (s64 y = 0; y < s64{destination.height}; ++y) {
            std::ranges::copy(std::span{written}.subspan(static_cast<size_t>(y * row * bytes),
                                                         static_cast<size_t>(row * bytes)),
                              surface.begin() + y * destination.pitch);
        }
    }
    return memory;
}

/// Blits between two surfaces and compares all of the memory, before and after them too.
void CheckBlit(BlitFixture& f, const Fermi2D::Surface& source, const Fermi2D::Surface& destination,
               const Rect& from, const Rect& to) {
    const std::vector<u8> source_memory = Pattern(1);
    const std::vector<u8> memory = Pattern(2);
    f.Write(BlitFixture::Source, source_memory);
    f.Write(BlitFixture::Destination, memory);
    REQUIRE(f.Blit(source, destination, MakeConfig(from, to)));
    const std::vector<u8> result = f.Read(BlitFixture::Destination);
    const std::vector<u8> expected = Expected(source, source_memory, destination, memory, from, to);
    CAPTURE(std::ranges::mismatch(result, expected).in1 - result.begin());
    CHECK((result == expected));
    CHECK((f.Read(BlitFixture::Source) == source_memory));
}

constexpr s32 Huge = 0x40000000;
} // Anonymous namespace

TEST_CASE("A software blit over an edge stays inside its surfaces", "[video_core][blit_edges]") {
    BlitFixture f;
    const bool source_block = GENERATE(false, true);
    const bool destination_block = GENERATE(false, true);
    const auto [from, to] = GENERATE(
        // Inside, and up to the last pixel of the width
        std::array{Rect{3, 2, 20, 9}, Rect{5, 4, 20, 9}},
        std::array{Rect{0, 0, 40, 20}, Rect{0, 0, 40, 20}},
        // Over the right and bottom edges of the source, by one and by many
        std::array{Rect{29, 0, 20, 9}, Rect{0, 0, 20, 9}},
        std::array{Rect{0, 12, 20, 9}, Rect{0, 0, 20, 9}},
        std::array{Rect{35, 18, 30, 15}, Rect{2, 1, 30, 15}},
        // From before the source
        std::array{Rect{-1, 0, 20, 9}, Rect{0, 0, 20, 9}},
        std::array{Rect{0, -1, 20, 9}, Rect{0, 0, 20, 9}},
        std::array{Rect{-7, -3, 20, 9}, Rect{1, 1, 20, 9}},
        // The same in the destination
        std::array{Rect{0, 0, 20, 9}, Rect{29, 0, 20, 9}},
        std::array{Rect{0, 0, 20, 9}, Rect{0, 12, 20, 9}},
        std::array{Rect{2, 1, 30, 15}, Rect{35, 18, 30, 15}},
        std::array{Rect{0, 0, 20, 9}, Rect{-1, 0, 20, 9}},
        std::array{Rect{0, 0, 20, 9}, Rect{0, -1, 20, 9}},
        // Over opposite corners
        std::array{Rect{-4, -4, 30, 15}, Rect{30, 12, 30, 15}},
        // Larger than the surfaces, over every edge
        std::array{Rect{0, 0, 65, 21}, Rect{0, 0, 65, 21}},
        std::array{Rect{-5, -6, 90, 40}, Rect{-5, -6, 90, 40}},
        std::array{Rect{-7, -8, 90, 40}, Rect{-5, -6, 90, 40}},
        // Right below the 4 GiB from which a blit is refused
        std::array{Rect{0, 0, 0xffff, 0x4000}, Rect{0, 0, 0xffff, 0x4000}},
        std::array{Rect{-0x8000, -0x1000, 0x10000, 0x3fff},
                   Rect{-0x8000, -0x1000, 0x10000, 0x3fff}});
    CAPTURE(source_block, destination_block, from.x, from.y, to.x, to.y);
    CheckBlit(f, MakeSurface(source_block), MakeSurface(destination_block), from, to);
}

TEST_CASE("A scaled software blit reads the right pixels", "[video_core][blit_edges]") {
    BlitFixture f;
    const bool block_linear = GENERATE(false, true);
    const auto [from, to] = GENERATE(
        // Lines twice, four times and one and a half times, up to the source's last
        std::array{Rect{0, 10, 20, 10}, Rect{0, 0, 20, 20}},
        std::array{Rect{20, 15, 20, 5}, Rect{3, 0, 20, 20}},
        std::array{Rect{0, 12, 20, 8}, Rect{0, 0, 40, 12}},
        // Three times, whose step isn't exact in binary
        std::array{Rect{3, 18, 2, 2}, Rect{1, 1, 6, 6}},
        std::array{Rect{0, 0, 40, 20}, Rect{-40, -20, 120, 60}},
        // Half of the lines and pixels, also from half a step before the corner; and less
        std::array{Rect{0, 0, 40, 20}, Rect{0, 0, 20, 10}},
        std::array{Rect{-1, -1, 40, 20}, Rect{0, 0, 20, 10}},
        std::array{Rect{0, 0, 40, 20}, Rect{2, 3, 7, 3}},
        // Over the edges of both
        std::array{Rect{30, 15, 20, 10}, Rect{20, 10, 40, 20}},
        // The last pixels and lines of a very large one, just under 4 GiB, of one pixel
        std::array{Rect{39, 19, 1, 1}, Rect{32 - 131'073, 20 - 8'191, 131'073, 8'191}});
    CAPTURE(block_linear, from.x, from.y, to.width, to.height);
    const auto surface = MakeSurface(block_linear);
    CheckBlit(f, surface, surface, from, to);
}

TEST_CASE("A software blit of a long row reads the right pixels", "[video_core][blit_edges]") {
    BlitFixture f;
    // The blit works in pieces of 1024 pixels. The last one can be whole or a part.
    const s32 width = GENERATE(1023, 1024, 1025, 2048, 2500);
    CAPTURE(width);
    auto source = MakeSurface(false, Format::R8_UNORM);
    source.width = source.pitch = 1000;
    source.height = 4;
    auto destination = source;
    destination.width = destination.pitch = 2600;
    // Scaled, and one that repeats the last pixel
    CheckBlit(f, source, destination, {3, 0, 990, 4}, {50, 0, width, 4});
    CheckBlit(f, source, destination, {3, 0, width, 4}, {50, 0, width, 4});
}

TEST_CASE("A software blit of any pixel size and block stays inside its surfaces",
          "[video_core][blit_edges]") {
    BlitFixture f;
    const Format format = GENERATE(Format::R8_UNORM, Format::R5G6B5_UNORM, Format::A8B8G8R8_UNORM,
                                   Format::R16G16B16A16_UNORM, Format::R32G32B32A32_FLOAT);
    const u32 block_height = GENERATE(0U, 1U);
    const auto [from, to] = GENERATE(std::array{Rect{-3, 9, 30, 15}, Rect{20, 2, 30, 15}},
                                     std::array{Rect{25, 13, 20, 10}, Rect{-3, 6, 30, 20}});
    auto surface = MakeSurface(true, format);
    surface.block_height.Assign(block_height);
    CAPTURE(PixelBytes(surface), block_height, from.x, to.x);
    CheckBlit(f, surface, surface, from, to);
    if (block_height == 0) {
        CheckBlit(f, MakeSurface(false, format), surface, from, to);
        CheckBlit(f, surface, MakeSurface(false, format), from, to);
    }
}

TEST_CASE("A software blit uses the first slice of a volume", "[video_core][blit_edges]") {
    BlitFixture f;
    // The register can have any depth, also zero.
    const u32 depth = GENERATE(0U, 1U, 2U, 4U);
    const u32 block_depth = GENERATE(0U, 1U);
    CAPTURE(depth, block_depth);
    auto source = MakeSurface(true);
    source.height = 8;
    source.depth = depth;
    source.block_depth.Assign(block_depth);
    auto destination = source;
    const Rect from{4, 3, 20, 8};
    const Rect to{1, 2, 20, 8};
    CheckBlit(f, source, destination, from, to);
}

TEST_CASE("The rows of a pitch surface end with its pitch in a software blit",
          "[video_core][blit_edges]") {
    // Its width can be zero, or more than the pitch holds, and the pitch part of a pixel longer.
    BlitFixture f;
    const u32 width = GENERATE(0U, 64U, 0x40000000U, 0xffffffffU);
    const u32 pitch = GENERATE(192U, 190U);
    const s32 row = GENERATE(47, 64, 0x7ffffff);
    CAPTURE(width, pitch, row);
    auto surface = MakeSurface(false);
    surface.width = width;
    surface.pitch = pitch;
    // CheckBlit takes RowPixels for the edge: the one that an accelerated blit has too.
    CHECK(VideoCommon::ImageInfo{surface}.size.width == RowPixels(surface));
    CHECK(VideoCommon::ImageInfo{MakeSurface(true)}.size.width == RowPixels(MakeSurface(true)));
    const Rect rect{0, 12, row, 8};
    CheckBlit(f, surface, MakeSurface(true), rect, rect);
    CheckBlit(f, MakeSurface(true), surface, rect, rect);
    CheckBlit(f, surface, surface, rect, rect);
}

TEST_CASE("A software blit between formats stays inside its surfaces", "[video_core][blit_edges]") {
    BlitFixture f;
    const bool block_linear = GENERATE(false, true);
    const auto [from, to] = GENERATE(std::array{Rect{3, 2, 20, 9}, Rect{5, 4, 20, 9}},
                                     std::array{Rect{-4, -4, 30, 15}, Rect{30, 12, 30, 15}},
                                     std::array{Rect{35, 18, 30, 15}, Rect{-2, -1, 30, 15}},
                                     std::array{Rect{30, 15, 20, 10}, Rect{20, 10, 40, 20}});
    CAPTURE(block_linear, from.x, from.y, to.x, to.y);
    const auto source = MakeSurface(block_linear);
    const auto destination = MakeSurface(block_linear, Format::A8R8G8B8_UNORM);
    const std::vector<u8> source_memory = Pattern(1);
    // The other format has red and blue the other way round.
    const auto swapped = [&](std::vector<u8> memory) {
        for (size_t i = 0; i < memory.size(); i += 4) {
            std::swap(memory[i], memory[i + 2]);
        }
        return memory;
    };
    const std::vector<u8> memory = Pattern(2);
    f.Write(BlitFixture::Source, source_memory);
    f.Write(BlitFixture::Destination, memory);
    REQUIRE(f.Blit(source, destination, MakeConfig(from, to)));
    CHECK((f.Read(BlitFixture::Destination) ==
           Expected(source, swapped(source_memory), destination, memory, from, to)));
}

TEST_CASE("A software blit its surfaces can't hold copies nothing", "[video_core][blit_edges]") {
    BlitFixture f;
    const bool source_block = GENERATE(false, true);
    const bool destination_block = GENERATE(false, true);
    CAPTURE(source_block, destination_block);
    const std::vector<u8> memory = Pattern(2);
    f.Write(BlitFixture::Source, Pattern(1));
    f.Write(BlitFixture::Destination, memory);
    auto source = MakeSurface(source_block);
    auto destination = MakeSurface(destination_block);
    const Rect inside{0, 0, 16, 8};
    SECTION("all outside") {
        const Rect outside = GENERATE(Rect{48, 0, 16, 8}, Rect{0, 20, 16, 8}, Rect{-16, 0, 16, 8},
                                      Rect{0, -8, 16, 8}, Rect{0x7fffff00, 0x7fffff00, 16, 8});
        CAPTURE(outside.x, outside.y);
        CHECK_FALSE(f.Blit(source, destination, MakeConfig(outside, inside)));
        CHECK_FALSE(f.Blit(source, destination, MakeConfig(inside, outside)));
    }
    SECTION("surfaces without pixels") {
        const bool lines = GENERATE(false, true);
        CAPTURE(lines);
        const Rect before = GENERATE(Rect{0, 0, 16, 8}, Rect{-4, -4, 16, 8});
        CAPTURE(before.x);
        const auto empty = [lines](Fermi2D::Surface surface) {
            (lines ? surface.height : surface.width) = 0;
            surface.pitch = lines ? surface.pitch : 0;
            return surface;
        };
        CHECK_FALSE(f.Blit(empty(source), destination, MakeConfig(before, inside)));
        CHECK_FALSE(f.Blit(source, empty(destination), MakeConfig(inside, before)));
    }
    // sw_blitter_bounds.cpp has a source mirrored along x, and an empty destination.
    SECTION("mirrored") {
        CHECK_FALSE(f.Blit(source, destination, MakeConfig({0, 12, 16, -8}, inside)));
        CHECK_FALSE(f.Blit(source, destination, MakeConfig(inside, {20, 0, -16, 8})));
        CHECK_FALSE(f.Blit(source, destination, MakeConfig(inside, {0, 12, 16, -8})));
    }
    SECTION("an empty source") {
        CHECK(f.Blit(source, destination, MakeConfig({0, 0, 16, 0}, inside)));
    }
    SECTION("4 GiB or more once converted") {
        source.format = Format::R8_UNORM;
        source.linear = Fermi2D::MemoryLayout::Pitch;
        source.pitch = source.width = source.height = 0x8000;
        CHECK_FALSE(f.Blit(source, destination, MakeConfig({0, 0, 0x8000, 0x8000}, inside)));
    }
    SECTION("whole packed surfaces of 4 GiB or more") {
        // 4 GiB, and 4 GiB and 1 KiB: 0 and 1 KiB in 32 bits
        const u32 lines = GENERATE(0x400000U, 0x400001U);
        source.width = 256;
        source.pitch = 1024;
        source.height = lines;
        source.linear = destination.linear;
        destination = source;
        const Rect whole{0, 0, 256, static_cast<s32>(lines)};
        CHECK_FALSE(f.Blit(source, destination, MakeConfig(whole, whole)));
    }
    SECTION("a row of blocks of 4 GiB or more") {
        source.width = Huge;
        source.linear = Fermi2D::MemoryLayout::BlockLinear;
        CHECK_FALSE(f.Blit(source, destination, MakeConfig(inside, inside)));
        CHECK_FALSE(f.Blit(destination, source, MakeConfig(inside, inside)));
    }
    CHECK((f.Read(BlitFixture::Destination) == memory));
}

TEST_CASE("A cut software blit reports the rows of blocks that it writes whole",
          "[video_core][blit_edges]") {
    const bool saved_ampere = Tegra::g_nx2_ampere;
    SCOPE_EXIT {
        Tegra::g_nx2_ampere = saved_ampere;
    };
    Tegra::g_nx2_ampere = true;
    BlitFixture f;
    f.memory->EnableNativeTiling();
    REQUIRE(f.memory->UsesNativeGobOrder());
    // 40x20 pixels of 4 bytes: three rows of three GOBs
    constexpr size_t row = 3 * 512;
    const auto [to, first, rows] =
        GENERATE(std::tuple{Rect{0, 0, 40, 20}, 0U, 3U}, std::tuple{Rect{-5, -6, 90, 40}, 0U, 3U},
                 std::tuple{Rect{-5, 8, 90, 8}, 1U, 1U}, std::tuple{Rect{-5, 9, 90, 7}, 0U, 0U},
                 std::tuple{Rect{1, 0, 90, 20}, 0U, 0U});
    CAPTURE(to.x, to.y);
    std::pair<GPUVAddr, size_t> native{1, 1};
    REQUIRE(f.Blit(MakeSurface(true), MakeSurface(true), MakeConfig(to, to), &native));
    CHECK(native.second == rows * row);
    CHECK(native.first ==
          (rows == 0 ? 0 : BlitFixture::Destination + BlitFixture::Offset + first * row));
}

TEST_CASE("A software blit of whole packed surfaces copies what one in rows does",
          "[video_core][blit_edges]") {
    using Operation = Fermi2D::Operation;
    const bool saved_ampere = Tegra::g_nx2_ampere;
    SCOPE_EXIT {
        Tegra::g_nx2_ampere = saved_ampere;
    };
    const bool native_order = GENERATE(false, true);
    Tegra::g_nx2_ampere = native_order;
    BlitFixture f;
    if (native_order) {
        f.memory->EnableNativeTiling();
    }
    REQUIRE(f.memory->UsesNativeGobOrder() == native_order);
    const bool block_linear = GENERATE(false, true);
    const Format format = GENERATE(Format::R8_UNORM, Format::R5G6B5_UNORM, Format::A8B8G8R8_UNORM,
                                   Format::R16G16B16A16_UNORM, Format::R32G32B32A32_FLOAT);
    const u32 block_height = GENERATE(0U, 1U, 2U);
    // 128 bytes by 32 lines: 4 KiB, so that two of them share pages
    auto source = MakeSurface(block_linear, format);
    source.width = 128 / PixelBytes(source);
    source.pitch = 128;
    source.height = 32;
    source.block_height.Assign(block_height);
    constexpr size_t size = 128 * 32;
    source.addr_lower = static_cast<u32>(BlitFixture::Source + BlitFixture::Offset);
    auto destination = source;
    // The same surface, some lines, GOBs or pages later or earlier, and next to it
    const s32 distance = GENERATE(0, 128, -128, 512, -1536, 0x800, -0x800, 0x1000, -0x1000);
    destination.addr_lower = source.addr_lower + static_cast<u32>(distance);
    CAPTURE(native_order, block_linear, PixelBytes(source), block_height, distance);

    const std::vector<u8> memory = Pattern(1);
    const Rect whole{0, 0, static_cast<s32>(source.width), static_cast<s32>(source.height)};
    std::array<std::vector<u8>, 2> results;
    std::array<std::pair<GPUVAddr, size_t>, 2> written;
    // Only a plain copy is done at once; the rows take any operation as one.
    for (const size_t i : {0U, 1U}) {
        f.Write(BlitFixture::Source, memory);
        auto config = MakeConfig(whole, whole);
        config.operation = i == 0 ? Operation::SrcCopy : Operation::SrcCopyAnd;
        Tegra::Engines::Blitter::SoftwareBlitEngine blitter{*f.memory};
        REQUIRE(blitter.Blit(source, destination, config, &written[i]));
        results[i] = f.Read(BlitFixture::Source);
    }
    // All of the source as it was before the blit
    std::vector<u8> expected = memory;
    std::memcpy(expected.data() + BlitFixture::Offset + distance,
                memory.data() + BlitFixture::Offset, size);
    CHECK((results[0] == expected));
    CHECK((results[1] == expected));
    CHECK((written[0] == written[1]));
    CHECK(written[0].second == (native_order && block_linear ? size : 0));
}

namespace {
/// Blits a pitch surface of one 32-bit float a pixel with the bilinear filter to another one.
/// These values and quarters of them are exact in floats, unlike in an 8-bit format.
std::vector<f32> BilinearBlit(BlitFixture& f, u32 width, const std::vector<f32>& pixels,
                              const Rect& from, const Rect& to, u32 to_width, u32 to_height) {
    auto source = MakeSurface(false, Format::R32_FLOAT);
    source.width = width;
    source.pitch = width * sizeof(f32);
    source.height = static_cast<u32>(pixels.size()) / width;
    auto destination = MakeSurface(false, Format::R32_FLOAT);
    destination.width = to_width;
    destination.pitch = to_width * sizeof(f32);
    destination.height = to_height;
    // What is around the source would show in the result.
    std::vector<u8> memory(BlitFixture::MemorySize, 0x4b);
    std::memcpy(memory.data() + BlitFixture::Offset, pixels.data(), pixels.size() * sizeof(f32));
    f.Write(BlitFixture::Source, memory);
    std::vector<u8> expected(BlitFixture::MemorySize, 0xee);
    f.Write(BlitFixture::Destination, expected);
    auto config = MakeConfig(from, to);
    config.filter = Fermi2D::Filter::Bilinear;
    REQUIRE(f.Blit(source, destination, config));
    const std::vector<u8> after = f.Read(BlitFixture::Destination);
    std::vector<f32> result(size_t{to_width} * to_height);
    std::memcpy(result.data(), after.data() + BlitFixture::Offset, result.size() * sizeof(f32));
    // Nothing around the destination
    std::memcpy(expected.data() + BlitFixture::Offset, result.data(), result.size() * sizeof(f32));
    CHECK((after == expected));
    return result;
}
} // Anonymous namespace

TEST_CASE("The bilinear filter of a software blit mixes the nearest pixels",
          "[video_core][blit_edges][blit_bilinear]") {
    BlitFixture f;
    // All worked out by hand. The centre of pixel i of n is at (i + 1/2) * source / n - 1/2.
    SECTION("twice as wide") {
        // At -1/4, 1/4, 3/4, 5/4, 7/4 and 9/4
        CHECK(BilinearBlit(f, 3, {0, 80, 200}, {0, 0, 3, 1}, {0, 0, 6, 1}, 6, 1) ==
              std::vector<f32>{0, 20, 60, 110, 170, 200});
    }
    SECTION("twice as high") {
        CHECK(BilinearBlit(f, 1, {0, 80, 200}, {0, 0, 1, 3}, {0, 0, 1, 6}, 1, 6) ==
              std::vector<f32>{0, 20, 60, 110, 170, 200});
    }
    SECTION("half") {
        // Between two pixels, on each axis
        CHECK(BilinearBlit(f, 4, {0, 20, 100, 140, 40, 60, 180, 220}, {0, 0, 4, 2}, {0, 0, 2, 1}, 2,
                           1) == std::vector<f32>{30, 160});
    }
    SECTION("three by two pixels to six by four") {
        // Lines at -1/4, 1/4, 3/4 and 5/4
        CHECK(BilinearBlit(f, 3, {0, 80, 208, 32, 160, 240}, {0, 0, 3, 2}, {0, 0, 6, 4}, 6, 4) ==
              std::vector<f32>{0,  20, 60,  112, 176, 208, 8,  31, 77,  129, 187, 216,
                               24, 53, 111, 163, 209, 232, 32, 64, 128, 180, 220, 240});
    }
    SECTION("rows longer than a piece of 1024 pixels") {
        // Pixel i at i/2 - 1/4, from pixels that are four times their position
        std::vector<f32> pixels(1100);
        for (size_t i = 0; i < pixels.size(); ++i) {
            pixels[i] = static_cast<f32>(4 * i);
        }
        std::vector<f32> expected(2200);
        for (size_t i = 0; i < expected.size(); ++i) {
            expected[i] = std::clamp(static_cast<f32>(2 * i) - 1.0f, 0.0f, 4396.0f);
        }
        const Rect from{0, 0, 1100, 1};
        const Rect to{0, 0, 2200, 1};
        CHECK((BilinearBlit(f, 1100, pixels, from, to, 2200, 1) == expected));
    }
    SECTION("cut on the left, and past the right edge of the source") {
        // Pixels 2 to 7 of eight, from the last two of three and two outside: at 1 + 3/4 ...
        CHECK(BilinearBlit(f, 3, {0, 80, 200}, {1, 0, 4, 1}, {-2, 0, 8, 1}, 6, 1) ==
              std::vector<f32>{170, 200, 200, 200, 200, 200});
    }
    // The same three pixels along each axis, over one edge at a time
    const bool along_y = GENERATE(false, true);
    CAPTURE(along_y);
    const auto along = [&](s32 from, s32 from_size, s32 to, s32 to_size) {
        const auto rect = [&](s32 first, s32 size) {
            return along_y ? Rect{0, first, 1, size} : Rect{first, 0, size, 1};
        };
        return BilinearBlit(f, along_y ? 1 : 3, {0, 80, 200}, rect(from, from_size),
                            rect(to, to_size), along_y ? 1 : 6, along_y ? 6 : 1);
    };
    const f32 old = std::bit_cast<f32>(0xeeeeeeeeU);
    SECTION("from before the source") {
        // At -5/4, -3/4, -1/4, 1/4, 3/4 and 5/4
        CHECK(along(-1, 3, 0, 6) == std::vector<f32>{0, 0, 0, 20, 60, 110});
    }
    SECTION("past the end of the source") {
        // At 3/4, 5/4, 7/4, 9/4, 11/4 and 13/4
        CHECK(along(1, 3, 0, 6) == std::vector<f32>{60, 110, 170, 200, 200, 200});
    }
    SECTION("from before the destination") {
        CHECK(along(0, 3, -2, 6) == std::vector<f32>{60, 110, 170, 200, old, old});
    }
    SECTION("past the end of the destination") {
        CHECK(along(0, 3, 3, 6) == std::vector<f32>{old, old, old, 0, 20, 60});
    }
    SECTION("neighbours outside the blit, inside the surface") {
        // At 3/4, 5/4, 7/4 and 9/4, from pixels 1 and 2
        CHECK(BilinearBlit(f, 4, {0, 80, 200, 240}, {1, 0, 2, 1}, {0, 0, 4, 1}, 4, 1) ==
              std::vector<f32>{60, 110, 170, 210});
    }
}

TEST_CASE("The bilinear filter of a software blit copies the pixels of one that isn't scaled",
          "[video_core][blit_edges][blit_bilinear]") {
    BlitFixture f;
    const Format format = GENERATE(Format::A8B8G8R8_UNORM, Format::A8R8G8B8_UNORM);
    const auto [from, to] = GENERATE(std::array{Rect{3, 2, 20, 9}, Rect{5, 4, 20, 9}},
                                     std::array{Rect{-4, -4, 30, 15}, Rect{30, 12, 30, 15}});
    const auto source = MakeSurface(true);
    const auto destination = MakeSurface(true, format);
    f.Write(BlitFixture::Source, Pattern(1));
    std::array<std::vector<u8>, 2> results;
    for (const auto filter : {Fermi2D::Filter::Point, Fermi2D::Filter::Bilinear}) {
        f.Write(BlitFixture::Destination, Pattern(2));
        auto config = MakeConfig(from, to);
        config.filter = filter;
        REQUIRE(f.Blit(source, destination, config));
        results[filter == Fermi2D::Filter::Point ? 0 : 1] = f.Read(BlitFixture::Destination);
    }
    CHECK((results[0] == results[1]));
    CHECK((results[0] != Pattern(2)));
}
