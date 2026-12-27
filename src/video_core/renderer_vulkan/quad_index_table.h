// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>

#include "common/alignment.h"
#include "common/common_types.h"

namespace Vulkan {

/// Quads of a quad list or strip of num_vertices vertices.
[[nodiscard]] constexpr u32 QuadCount(u32 num_vertices, bool is_strip) noexcept {
    if (num_vertices < 4) {
        return 0;
    }
    return is_strip ? (num_vertices - 2) / 2 : num_vertices / 4;
}

/// The vertices the index table has to cover for an array draw of `count` vertices from `first`.
/// None if the draw has no quad, or if its vertices go past what 32-bit indices reach.
[[nodiscard]] constexpr std::optional<u32> QuadTableVertices(u32 first, u32 count,
                                                             bool is_strip) noexcept {
    const u64 end = u64{first} + count;
    if (QuadCount(count, is_strip) == 0 || end > (std::numeric_limits<u32>::max)()) {
        return std::nullopt;
    }
    return static_cast<u32>(end);
}

/// The quad of QuadIndexBuffer's index table where a draw from vertex `first` starts. The table
/// has four parts, whose quads start at vertices 0 to 3, each with the quads of table_vertices
/// vertices. Within a part, a list's quads are four vertices apart and a strip's two.
[[nodiscard]] constexpr size_t QuadTableStart(u32 table_vertices, u32 first,
                                              bool is_strip) noexcept {
    const u32 part = first % 4;
    const u32 quads_before = (first - part) / (is_strip ? 2 : 4);
    return size_t{part} * QuadCount(table_vertices, is_strip) + quads_before;
}

/// What QuadIndexedPass reads of an index buffer.
struct QuadIndexInput {
    u32 num_indices; ///< The draw's indices that are in the buffer
    u32 range;       ///< Bytes to bind for them, zero if there are none
};

/// The input of a draw of num_indices indices from an index buffer of `size` bytes at `offset`. The
/// pass reads whole words counted from the offset, so for offsets that are multiples of 4 the range
/// ends with one. That never goes past the host buffer, whose size is a multiple of the page size.
[[nodiscard]] constexpr QuadIndexInput MakeQuadIndexInput(u32 offset, u32 size, u32 num_indices,
                                                          u32 index_shift) noexcept {
    const u32 bound = (std::min)(num_indices, size >> index_shift);
    if (bound == 0) {
        return {};
    }
    const u64 end = Common::AlignUp(u64{offset} + (u64{bound} << index_shift), sizeof(u32));
    return {.num_indices = bound, .range = static_cast<u32>(end - offset)};
}

} // namespace Vulkan
