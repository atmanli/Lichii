// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <span>

#include "common/alignment.h"
#include "common/literals.h"
#include "common/logging.h"
#include "common/scratch_buffer.h"
#include "video_core/engines/sw_blitter/blitter.h"
#include "video_core/engines/sw_blitter/converter.h"
#include "video_core/guest_memory.h"
#include "video_core/memory_manager.h"
#include "video_core/surface.h"
#include "video_core/textures/decoders.h"

namespace Tegra {
class MemoryManager;
}

using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::PixelFormatFromRenderTargetFormat;

namespace Tegra::Engines::Blitter {

using namespace Texture;
using namespace Common::Literals;

namespace {

constexpr size_t ir_components = 4;

/// Neither the part of a surface that a blit reads or writes nor its converted pixels take more,
/// whatever sizes the game gives: the swizzle routines work in 32 bits.
constexpr u64 MaxBufferSize = (std::numeric_limits<u32>::max)();

/// The product, or the largest u64 when it doesn't fit.
constexpr u64 SaturatingMultiply(u64 a, u64 b) {
    constexpr u64 max = (std::numeric_limits<u64>::max)();
    return b != 0 && a > max / b ? max : a * b;
}

/// A blit along x or along y: the pixels it writes, and where each one comes from.
class Axis {
public:
    /// Nothing when the blit is all outside one of the surfaces. The sizes are those of the
    /// surfaces, and an extent can be larger, but not zero or mirrored.
    static std::optional<Axis> Make(s32 src_begin, s32 src_end, u32 src_size, s32 dst_begin,
                                    s32 dst_end, u32 dst_size, bool bilinear) {
        if (src_size == 0 || dst_size == 0 || src_end <= 0 || dst_end <= 0 ||
            src_begin >= s64{src_size} || dst_begin >= s64{dst_size}) {
            return std::nullopt;
        }
        Axis axis;
        axis.src_origin = src_begin;
        axis.src_extent = static_cast<u64>(s64{src_end} - src_begin);
        axis.dst_extent = static_cast<u64>(s64{dst_end} - dst_begin);
        axis.src_last = s64{src_size} - 1;
        axis.dst_first = static_cast<u32>((std::max)(dst_begin, 0));
        axis.dst_count =
            static_cast<u32>((std::min)(s64{dst_end}, s64{dst_size}) - s64{axis.dst_first});
        axis.skipped = static_cast<u64>(s64{axis.dst_first} - dst_begin);
        const u32 last = axis.dst_count - 1;
        axis.src_first = bilinear ? axis.Neighbours(0).low : axis.Source(0);
        axis.src_count =
            (bilinear ? axis.Neighbours(last).high : axis.Source(last)) - axis.src_first + 1;
        return axis;
    }

    /// The pixel of the source that the nearest filter takes for one of the dst_count that are
    /// written. One outside the source is the nearest inside.
    [[nodiscard]] u32 Source(u32 index) const {
        const auto step = static_cast<s64>((skipped + index) * src_extent / dst_extent);
        return static_cast<u32>(std::clamp(src_origin + step, s64{0}, src_last));
    }
    /// The two pixels that the bilinear filter mixes, and how much of the second one: those whose
    /// centres are around the centre of the pixel written, as in the accelerated path.
    struct Pair {
        u32 low;
        u32 high;
        f32 weight;
    };
    [[nodiscard]] Pair Neighbours(u32 index) const {
        // origin + (position + 1/2) * src_extent / dst_extent - 1/2, over 2 * dst_extent
        const u64 position = (skipped + index) * src_extent;
        const s64 whole = static_cast<s64>(position / dst_extent);
        const s64 rest = static_cast<s64>(2 * (position % dst_extent) + src_extent) -
                         static_cast<s64>(dst_extent);
        const s64 unit = static_cast<s64>(2 * dst_extent);
        // Rounded down also below zero
        const s64 steps = rest >= 0 ? rest / unit : -1;
        const s64 fraction = rest - steps * unit;
        const s64 low = src_origin + whole + steps;
        const s64 high = low + (fraction != 0 ? 1 : 0);
        return {static_cast<u32>(std::clamp(low, s64{0}, src_last)),
                static_cast<u32>(std::clamp(high, s64{0}, src_last)),
                static_cast<f32>(static_cast<f64>(fraction) / static_cast<f64>(unit))};
    }
    [[nodiscard]] bool IsScaled() const {
        return src_extent != dst_extent;
    }
    /// Whether the pixels go one to one, without one repeated at an edge.
    [[nodiscard]] bool IsDirect() const {
        return !IsScaled() && src_count == dst_count;
    }

    u32 dst_first{}; ///< In the destination
    u32 dst_count{};
    u32 src_first{}; ///< In the source: only what is read
    u32 src_count{};

private:
    s64 src_origin{};
    s64 src_last{};
    u64 src_extent{};
    u64 dst_extent{};
    u64 skipped{}; ///< Pixels of the blit before the destination
};

/// The rows are sampled in pieces of this many pixels, so that where they come from fits in a small
/// table: a row can have two billion.
constexpr u32 PiecePixels = 1024;

/// Copies pixels of PixelBytes bytes, or of pixel_bytes when that is zero. The input has the
/// pixels that the two axes read, and the output those that they write.
template <size_t PixelBytes = 0>
void SampleNearest(std::span<const u8> input, std::span<u8> output, const Axis& x_axis,
                   const Axis& y_axis, size_t pixel_bytes = PixelBytes) {
    const size_t bytes = PixelBytes != 0 ? PixelBytes : pixel_bytes;
    const size_t row = size_t{x_axis.dst_count} * bytes;
    std::array<u32, PiecePixels> columns;
    for (u32 first = 0, count = 0; first < x_axis.dst_count; first += count) {
        count = (std::min)(PiecePixels, x_axis.dst_count - first);
        for (u32 x = 0; x < count; ++x) {
            columns[x] = x_axis.Source(first + x) - x_axis.src_first;
        }
        for (u32 y = 0; y < y_axis.dst_count; ++y) {
            const u8* const line = input.data() + size_t{y_axis.Source(y) - y_axis.src_first} *
                                                      x_axis.src_count * bytes;
            u8* write_to = output.data() + y * row + first * bytes;
            for (const u32 column : std::span{columns}.first(count)) {
                std::memcpy(write_to, line + column * bytes, bytes);
                write_to += bytes;
            }
        }
    }
}

/// Mixes the four pixels around each one, with the input and the output as in SampleNearest.
void SampleBilinear(std::span<const f32> input, std::span<f32> output, const Axis& x_axis,
                    const Axis& y_axis) {
    const size_t row = size_t{x_axis.dst_count} * ir_components;
    const auto line = [&](u32 y) {
        return input.data() + size_t{y - y_axis.src_first} * x_axis.src_count * ir_components;
    };
    std::array<Axis::Pair, PiecePixels> columns;
    for (u32 first = 0, count = 0; first < x_axis.dst_count; first += count) {
        count = (std::min)(PiecePixels, x_axis.dst_count - first);
        for (u32 x = 0; x < count; ++x) {
            columns[x] = x_axis.Neighbours(first + x);
        }
        for (u32 y = 0; y < y_axis.dst_count; ++y) {
            const Axis::Pair lines = y_axis.Neighbours(y);
            const f32* const top = line(lines.low);
            const f32* const bottom = line(lines.high);
            f32* write_to = output.data() + y * row + first * ir_components;
            for (const Axis::Pair& column : std::span{columns}.first(count)) {
                const size_t left = size_t{column.low - x_axis.src_first} * ir_components;
                const size_t right = size_t{column.high - x_axis.src_first} * ir_components;
                for (size_t i = 0; i < ir_components; ++i) {
                    *write_to++ =
                        std::lerp(std::lerp(top[left + i], top[right + i], column.weight),
                                  std::lerp(bottom[left + i], bottom[right + i], column.weight),
                                  lines.weight);
                }
            }
        }
    }
}

template <bool unpack>
void ProcessPitchLinear(std::span<const u8> input, std::span<u8> output, size_t extent_x,
                        size_t extent_y, u32 pitch, u32 x0, u32 y0, size_t bpp) {
    const size_t base_offset = x0 * bpp;
    const size_t copy_size = extent_x * bpp;
    for (size_t y = 0; y < extent_y; y++) {
        const size_t first_offset = (y + y0) * pitch + base_offset;
        const size_t second_offset = y * extent_x * bpp;
        u8* write_to = unpack ? &output[first_offset] : &output[second_offset];
        const u8* read_from = unpack ? &input[second_offset] : &input[first_offset];
        std::memcpy(write_to, read_from, copy_size);
    }
}

struct SubSurface {
    u64 offset;   ///< From the surface's address
    u64 size;     ///< Bytes
    u32 height;   ///< Lines the part has
    u32 origin_y; ///< The blit's first line in it
};

bool IsPackedSurface(const Fermi2D::Surface& surface, u32 width, u32 height, u32 bytes_per_pixel) {
    if (surface.height != height || surface.depth != 1 || surface.layer != 0) {
        return false;
    }
    const size_t row_bytes = size_t{width} * bytes_per_pixel;
    if (surface.linear == Fermi2D::MemoryLayout::Pitch) {
        return surface.pitch == row_bytes;
    }
    return surface.linear == Fermi2D::MemoryLayout::BlockLinear && surface.width == width &&
           surface.block_width == 0 && surface.block_depth == 0 &&
           std::has_single_bit(bytes_per_pixel) && row_bytes % GOB_SIZE_X == 0 &&
           height % (GOB_SIZE_Y << surface.block_height) == 0;
}

/// The pixels a surface has in a row, as the texture cache counts them. A pitch one has those of
/// its pitch: its width can be zero, or more than the pitch holds.
u32 RowPixels(const Fermi2D::Surface& surface, u32 bytes_per_pixel) {
    return surface.linear == Fermi2D::MemoryLayout::BlockLinear ? surface.width
                                                                : surface.pitch / bytes_per_pixel;
}

/// The part of a surface a blit covers: the rows of blocks (block linear) or the lines (pitch) from
/// its first line to its last. A tile copied into a layer of a large texture used to read and write
/// back the whole layer (64-256 MiB), which also gave every block of a Switch 2 sparse layer
/// memory. A blit is in the first slice of a volume, whatever depth it has, as in the texture
/// cache. The rectangle is inside the surface. Nothing when the part is larger than a buffer can
/// be.
std::optional<SubSurface> CoveredRows(const Fermi2D::Surface& surface, u32 bytes_per_pixel, u32 x,
                                      u32 y, u32 width, u32 height) {
    SubSurface part{};
    if (surface.linear == Fermi2D::MemoryLayout::BlockLinear) {
        const u32 lines_shift = GOB_SIZE_Y_SHIFT + surface.block_height;
        const u64 row = Common::AlignUpLog2(u64{surface.width} * bytes_per_pixel, GOB_SIZE_X_SHIFT);
        const u64 row_size = SaturatingMultiply(row, u64{1} << (lines_shift + surface.block_depth));
        const u64 first_row = y >> lines_shift;
        const u64 rows = ((u64{y} + height - 1) >> lines_shift) - first_row + 1;
        part = {SaturatingMultiply(first_row, row_size), SaturatingMultiply(rows, row_size),
                static_cast<u32>(rows << lines_shift),
                static_cast<u32>(y - (first_row << lines_shift))};
    } else {
        part = {u64{y} * surface.pitch,
                (u64{height} - 1) * surface.pitch + (u64{x} + width) * bytes_per_pixel, height, 0};
    }
    if (part.size > MaxBufferSize || part.offset == (std::numeric_limits<u64>::max)()) {
        return std::nullopt;
    }
    return part;
}

} // namespace

struct SoftwareBlitEngine::BlitEngineImpl {
    Common::ScratchBuffer<u8> tmp_buffer;
    Common::ScratchBuffer<u8> src_buffer;
    Common::ScratchBuffer<u8> dst_buffer;
    Common::ScratchBuffer<f32> intermediate_src;
    Common::ScratchBuffer<f32> intermediate_dst;

    // Buffers grown for one large surface are freed after the blit rather than kept for the rest
    // of the session; small ones stay. 16 MiB kept title 1's boot mip blits (64/16/4/1 MiB levels)
    // in 16 such buffers, 256 MiB, across its 2D engines.
    void ReleaseLargeBuffers() {
        constexpr size_t LargeCapacity = 2_MiB;
        for (auto* const buffer : {&tmp_buffer, &src_buffer, &dst_buffer}) {
            if (buffer->capacity() > LargeCapacity) {
                buffer->release();
            }
        }
        for (auto* const buffer : {&intermediate_src, &intermediate_dst}) {
            if (buffer->capacity() * sizeof(f32) > LargeCapacity) {
                buffer->release();
            }
        }
    }
    ConverterFactory converter_factory;
};

SoftwareBlitEngine::SoftwareBlitEngine(MemoryManager& memory_manager_)
    : memory_manager{memory_manager_} {
    impl = std::make_unique<BlitEngineImpl>();
}

SoftwareBlitEngine::~SoftwareBlitEngine() = default;

bool SoftwareBlitEngine::Blit(Fermi2D::Surface& src, Fermi2D::Surface& dst,
                              Fermi2D::Config& config,
                              std::pair<GPUVAddr, size_t>* written_native_range) {
    if (written_native_range != nullptr) {
        *written_native_range = {};
    }
    // Unsigned, as a signed difference can overflow.
    const auto extent = [](s32 begin, s32 end) {
        return static_cast<u32>(end) - static_cast<u32>(begin);
    };
    const u32 src_extent_x = extent(config.src_x0, config.src_x1);
    const u32 src_extent_y = extent(config.src_y0, config.src_y1);

    const u32 dst_extent_x = extent(config.dst_x0, config.dst_x1);
    const u32 dst_extent_y = extent(config.dst_y0, config.dst_y1);
    if (config.src_x1 < config.src_x0 || config.src_y1 < config.src_y0 ||
        config.dst_x1 < config.dst_x0 || config.dst_y1 < config.dst_y0) {
        // A mirrored blit, which only the accelerated path draws: its extents wrap to 4 billion
        // pixels here. One past the surface's edge is not refused: pitch linear surfaces can have
        // a width of 0, and the lines a block linear one has are still copied.
        LOG_ERROR(HW_GPU,
                  "SoftwareBlit: ({}, {})-({}, {}) to ({}, {})-({}, {}) is mirrored, skipping it",
                  config.src_x0, config.src_y0, config.src_x1, config.src_y1, config.dst_x0,
                  config.dst_y0, config.dst_x1, config.dst_y1);
        return false;
    }
    if (src_extent_x == 0 || src_extent_y == 0 || dst_extent_x == 0 || dst_extent_y == 0) {
        // Nothing to blit; the resamplers below would also divide by a zero extent.
        return true;
    }
    // Both sizes below drive the row arithmetic of this software copy, and the destination ones
    // are used for writes. Guessing four bytes per pixel for an undecodable format makes a copy
    // write past the end of the bounded span, so refuse the blit instead of guessing. The
    // accelerated path does not use these and is not affected.
    const auto src_pixel_format = VideoCore::Surface::TryPixelFormatFromRenderTargetFormat(src.format);
    const auto dst_pixel_format = VideoCore::Surface::TryPixelFormatFromRenderTargetFormat(dst.format);
    if (!src_pixel_format || !dst_pixel_format) {
        static std::mutex mutex;
        static std::set<u32> logged;
        bool should_log = false;
        {
            const std::scoped_lock lock{mutex};
            const u32 undecoded = src_pixel_format ? static_cast<u32>(dst.format)
                                                  : static_cast<u32>(src.format);
            should_log = logged.size() < 8 && logged.emplace(undecoded).second;
        }
        if (should_log) {
            LOG_CRITICAL(HW_GPU,
                         "SoftwareBlit: undecodable {} format, skipping the copy instead of "
                         "guessing a pixel size",
                         src_pixel_format ? "destination" : "source");
        }
        return false;
    }
    const auto src_bytes_per_pixel = BytesPerBlock(*src_pixel_format);
    const auto dst_bytes_per_pixel = BytesPerBlock(*dst_pixel_format);
    // A copy of 4 GiB or more never worked: its size used to wrap in 32 bits.
    const auto fits = [](u32 extent_x, u32 extent_y, u32 bytes_per_pixel) {
        return u64{extent_x} * extent_y <= std::numeric_limits<u32>::max() / bytes_per_pixel;
    };
    if (!fits(src_extent_x, src_extent_y, src_bytes_per_pixel) ||
        !fits(dst_extent_x, dst_extent_y, dst_bytes_per_pixel)) {
        LOG_ERROR(HW_GPU, "SoftwareBlit: {}x{} to {}x{} is 4 GiB or more, skipping it",
                  src_extent_x, src_extent_y, dst_extent_x, dst_extent_y);
        return false;
    }
    const bool scaled = src_extent_x != dst_extent_x || src_extent_y != dst_extent_y;
    // Without a scale, every pixel is one of the source's.
    const bool bilinear = scaled && config.filter == Fermi2D::Filter::Bilinear;
    const std::optional<Axis> x_axis =
        Axis::Make(config.src_x0, config.src_x1, RowPixels(src, src_bytes_per_pixel), config.dst_x0,
                   config.dst_x1, RowPixels(dst, dst_bytes_per_pixel), bilinear);
    const std::optional<Axis> y_axis =
        Axis::Make(config.src_y0, config.src_y1, src.height, config.dst_y0, config.dst_y1,
                   dst.height, bilinear);
    if (!x_axis || !y_axis) {
        if (static std::atomic<u32> logged{}; logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(HW_GPU, "Skipping a software 2D blit outside its surfaces");
        }
        return false;
    }
    const bool converts = src.format != dst.format || bilinear;

    // Only what is read and written, which the surfaces have: a blit can be larger.
    const u64 src_pixels = u64{x_axis->src_count} * y_axis->src_count;
    const u64 dst_pixels = u64{x_axis->dst_count} * y_axis->dst_count;
    const std::optional<SubSurface> src_part =
        CoveredRows(src, src_bytes_per_pixel, x_axis->src_first, y_axis->src_first,
                    x_axis->src_count, y_axis->src_count);
    const std::optional<SubSurface> dst_part =
        CoveredRows(dst, dst_bytes_per_pixel, x_axis->dst_first, y_axis->dst_first,
                    x_axis->dst_count, y_axis->dst_count);
    const u64 converted_size = converts ? ir_components * sizeof(f32) : 0;
    const u64 pixel_size =
        (std::max)({u64{src_bytes_per_pixel}, u64{dst_bytes_per_pixel}, converted_size});
    if (!src_part || !dst_part || (std::max)(src_pixels, dst_pixels) > MaxBufferSize / pixel_size) {
        if (static std::atomic<u32> logged{}; logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(HW_GPU, "Skipping a software 2D blit that needs a buffer of 4 GiB or more");
        }
        return false;
    }

    if (!converts && !scaled && config.operation == Fermi2D::Operation::SrcCopy &&
        config.src_x0 == 0 && config.src_y0 == 0 && config.dst_x0 == 0 && config.dst_y0 == 0 &&
        src.linear == dst.linear &&
        (src.linear == Fermi2D::MemoryLayout::Pitch || src.block_height == dst.block_height) &&
        IsPackedSurface(src, src_extent_x, src_extent_y, src_bytes_per_pixel) &&
        IsPackedSurface(dst, dst_extent_x, dst_extent_y, dst_bytes_per_pixel)) {
        // The blit covers both surfaces, which have no padding: the parts checked above are their
        // pixels, from their addresses and of one size.
        const size_t copy_size = static_cast<size_t>(dst_part->size);
        impl->src_buffer.resize_destructive(copy_size);
        memory_manager.ReadBlock(src.Address(), impl->src_buffer.data(), copy_size);
        memory_manager.FlushRegion(dst.Address(), copy_size);
        memory_manager.WriteBlock(dst.Address(), impl->src_buffer.data(), copy_size);
        if (written_native_range != nullptr && dst.linear == Fermi2D::MemoryLayout::BlockLinear &&
            memory_manager.UsesNativeGobOrder()) {
            *written_native_range = {dst.Address(), copy_size};
        }
        impl->ReleaseLargeBuffers();
        return true;
    }

    // Do actual Blit

    impl->src_buffer.resize_destructive(static_cast<size_t>(src_pixels * src_bytes_per_pixel));
    impl->dst_buffer.resize_destructive(static_cast<size_t>(dst_pixels * dst_bytes_per_pixel));
    {
        Tegra::Memory::GpuGuestMemory<u8, Tegra::Memory::GuestMemoryFlags::SafeRead> tmp_buffer(
            memory_manager, src.Address() + src_part->offset, static_cast<size_t>(src_part->size),
            &impl->tmp_buffer);
        if (src.linear == Fermi2D::MemoryLayout::BlockLinear) {
            UnswizzleSubrect(impl->src_buffer, tmp_buffer, src_bytes_per_pixel, src.width,
                             src_part->height, 1, x_axis->src_first, src_part->origin_y,
                             x_axis->src_count, y_axis->src_count, src.block_height,
                             src.block_depth, x_axis->src_count * src_bytes_per_pixel,
                             memory_manager.UsesNativeGobOrder());
        } else {
            ProcessPitchLinear<false>(tmp_buffer, impl->src_buffer, x_axis->src_count,
                                      y_axis->src_count, src.pitch, x_axis->src_first,
                                      src_part->origin_y, src_bytes_per_pixel);
        }
    }

    // Conversion Phase
    if (converts) {
        impl->intermediate_src.resize_destructive(static_cast<size_t>(src_pixels) * ir_components);
        impl->intermediate_dst.resize_destructive(static_cast<size_t>(dst_pixels) * ir_components);
        impl->converter_factory.GetFormatConverter(src.format)
            ->ConvertTo(impl->src_buffer, impl->intermediate_src);
        if (bilinear) {
            SampleBilinear(impl->intermediate_src, impl->intermediate_dst, *x_axis, *y_axis);
        } else {
            const std::span<const f32> from{impl->intermediate_src};
            const std::span<f32> to{impl->intermediate_dst};
            SampleNearest<ir_components * sizeof(f32)>(
                {reinterpret_cast<const u8*>(from.data()), from.size_bytes()},
                {reinterpret_cast<u8*>(to.data()), to.size_bytes()}, *x_axis, *y_axis);
        }
        impl->converter_factory.GetFormatConverter(dst.format)
            ->ConvertFrom(impl->intermediate_dst, impl->dst_buffer);
    } else if (x_axis->IsDirect() && y_axis->IsDirect()) {
        impl->dst_buffer.swap(impl->src_buffer);
    } else {
        SampleNearest(impl->src_buffer, impl->dst_buffer, *x_axis, *y_axis, dst_bytes_per_pixel);
    }

    {
        Tegra::Memory::GpuGuestMemoryScoped<u8, Tegra::Memory::GuestMemoryFlags::SafeReadWrite>
            tmp_buffer(memory_manager, dst.Address() + dst_part->offset,
                       static_cast<size_t>(dst_part->size), &impl->tmp_buffer);
        if (dst.linear == Fermi2D::MemoryLayout::BlockLinear) {
            SwizzleSubrect(tmp_buffer, impl->dst_buffer, dst_bytes_per_pixel, dst.width,
                           dst_part->height, 1, x_axis->dst_first, dst_part->origin_y,
                           x_axis->dst_count, y_axis->dst_count, dst.block_height, dst.block_depth,
                           x_axis->dst_count * dst_bytes_per_pixel,
                           memory_manager.UsesNativeGobOrder());
        } else {
            ProcessPitchLinear<true>(impl->dst_buffer, tmp_buffer, x_axis->dst_count,
                                     y_axis->dst_count, dst.pitch, x_axis->dst_first,
                                     dst_part->origin_y, dst_bytes_per_pixel);
        }
    } // tmp_buffer writes the destination back here
    if (written_native_range != nullptr && dst.linear == Fermi2D::MemoryLayout::BlockLinear &&
        memory_manager.UsesNativeGobOrder() && dst.depth == 1 && x_axis->dst_count == dst.width &&
        dst_part->origin_y == 0 &&
        (y_axis->dst_count == dst_part->height || y_axis->dst_count == dst.height)) {
        *written_native_range = {dst.Address() + dst_part->offset,
                                 static_cast<size_t>(dst_part->size)};
    }
    impl->ReleaseLargeBuffers();
    return true;
}

} // namespace Tegra::Engines::Blitter
