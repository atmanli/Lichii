// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <limits>

#include "common/algorithm.h"
#include "common/assert.h"
#include "video_core/engines/engine_upload.h"
#include "video_core/guest_memory.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/textures/decoders.h"

namespace Tegra::Engines::Upload {

namespace {

/// The power of two bytes a swizzled upload moves per element (ProcessData).
u32 SwizzleBppShift(const Registers& regs) {
    return Common::FoldRight(
        4U, [](u32 x, u32 y) { return (std::min)(x, static_cast<u32>(std::countr_zero(y))); },
        regs.dest.width, regs.line_length_in, regs.dest.x, static_cast<u32>(regs.dest.Address()));
}

} // Anonymous namespace

WrittenRange UploadedRange(const Registers& regs, bool is_linear) {
    const GPUVAddr address = regs.dest.Address();
    if (is_linear) {
        if (regs.line_count == 0 || regs.line_length_in == 0) {
            return {};
        }
        // The last line ends last, whatever the pitch.
        return {address, u64{regs.dest.pitch} * (regs.line_count - 1) + regs.line_length_in};
    }
    const u32 bpp_shift = SwizzleBppShift(regs);
    return {address, Tegra::Texture::CalculateSize(
                         true, 1U << bpp_shift, regs.dest.width >> bpp_shift, regs.dest.height,
                         regs.dest.depth, regs.dest.BlockHeight(), regs.dest.BlockDepth())};
}

State::State(MemoryManager& memory_manager_, Registers& regs_)
    : regs{regs_}, memory_manager{memory_manager_} {}

State::~State() = default;

void State::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

void State::ProcessExec(const bool is_linear_) {
    write_offset = 0;
    flushed_offset = 0;
    // line_length_in and line_count are full guest-controlled u32 registers. Reject a
    // transfer whose byte count no longer fits copy_size instead of wrapping the
    // staging buffer to a size smaller than the copy loop walks.
    const u64 total_size = u64{regs.line_length_in} * u64{regs.line_count};
    if (total_size > std::numeric_limits<u32>::max()) {
        LOG_ERROR(HW_GPU,
                  "Discarding inline upload of {} bytes (line_length_in={}, line_count={})",
                  total_size, regs.line_length_in, regs.line_count);
        copy_size = 0;
        inner_buffer.resize_destructive(0);
        is_linear = is_linear_;
        return;
    }
    copy_size = static_cast<u32>(total_size);
    inner_buffer.resize_destructive(copy_size);
    is_linear = is_linear_;
}

void State::ProcessData(const u32 data, const bool is_last_call) {
    const u32 sub_copy_size = (std::min)(4U, copy_size - write_offset);
    if (sub_copy_size != 0) {
        std::memcpy(&inner_buffer[write_offset], &data, sub_copy_size);
        write_offset += sub_copy_size;
    }
    if (!is_last_call) {
        return;
    }
    if (native_partial && is_linear && regs.line_count == 1) {
        const u32 count = write_offset - flushed_offset;
        if (count) {
            rasterizer->AccelerateInlineToMemory(regs.dest.Address() + flushed_offset, count,
                std::span<const u8>{inner_buffer.data() + flushed_offset, count});
            flushed_offset = write_offset;
        }
        return;
    }
    ProcessData(inner_buffer);
}

void State::ProcessData(const u32* data, size_t num_data) {
    if (native_partial && is_linear && regs.line_count == 1) {
        const auto count = std::min<size_t>(num_data * sizeof(u32), copy_size - write_offset);
        if (count) {
            rasterizer->AccelerateInlineToMemory(regs.dest.Address() + write_offset, count,
                std::span<const u8>{reinterpret_cast<const u8*>(data), count});
            write_offset += static_cast<u32>(count);
            flushed_offset = write_offset;
        }
        return;
    }
    std::span<const u8> read_buffer(reinterpret_cast<const u8*>(data), num_data * sizeof(u32));
    ProcessData(read_buffer);
}

void State::ProcessData(std::span<const u8> read_buffer) {
    const GPUVAddr address{regs.dest.Address()};
    if (is_linear) {
        // The pushed words may cover fewer lines than line_count declares; never read
        // past the data actually staged.
        for (size_t line = 0; line < regs.line_count; ++line) {
            const size_t offset = line * static_cast<size_t>(regs.line_length_in);
            if (offset >= read_buffer.size()) {
                break;
            }
            const size_t line_size = (std::min)(static_cast<size_t>(regs.line_length_in),
                                                read_buffer.size() - offset);
            const GPUVAddr dest_line = address + line * regs.dest.pitch;
            const std::span<const u8> buffer(read_buffer.data() + offset, line_size);
            rasterizer->AccelerateInlineToMemory(dest_line, line_size, buffer);
        }
    } else {
        // As UploadedRange places it.
        const u32 bpp_shift = SwizzleBppShift(regs);
        const u32 width = regs.dest.width >> bpp_shift;
        const u32 x_elements = regs.line_length_in >> bpp_shift;
        const u32 x_offset = regs.dest.x >> bpp_shift;
        const u32 bytes_per_pixel = 1U << bpp_shift;
        const std::size_t dst_size = Tegra::Texture::CalculateSize(
            true, bytes_per_pixel, width, regs.dest.height, regs.dest.depth,
            regs.dest.BlockHeight(), regs.dest.BlockDepth());
        if (dst_size > std::numeric_limits<u32>::max()) {
            LOG_ERROR(HW_GPU, "Discarding swizzled upload of {} bytes ({}x{}x{} dest)", dst_size,
                      width, regs.dest.height, regs.dest.depth);
            return;
        }

        Tegra::Memory::GpuGuestMemoryScoped<u8,
                                            Tegra::Memory::GuestMemoryFlags::SafeReadCachedWrite>
            tmp(memory_manager, address, dst_size, &tmp_buffer);

        Tegra::Texture::SwizzleSubrect(tmp, read_buffer, bytes_per_pixel, width, regs.dest.height,
                                       regs.dest.depth, x_offset, regs.dest.y, x_elements,
                                       regs.line_count, regs.dest.BlockHeight(),
                                       regs.dest.BlockDepth(), regs.line_length_in,
                                       memory_manager.UsesNativeTiling());
    }
}

} // namespace Tegra::Engines::Upload
