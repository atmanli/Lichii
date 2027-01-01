// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <span>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"

namespace Vulkan {

// The mesh fallback adds storage-buffer bindings for its output (mesh-only), or
// output, task payload, offsets and indirect arguments (task + mesh). Check
// against the final descriptor set limit without overflowing guest + auxiliary.
[[nodiscard]] constexpr bool FitsStorageBufferSetLimit(std::size_t guest_buffers,
                                                       std::size_t auxiliary_buffers,
                                                       std::size_t set_limit) noexcept {
    return set_limit == 0 ||
           (guest_buffers <= set_limit && auxiliary_buffers <= set_limit - guest_buffers);
}

// The mesh fallback gives the task and mesh programs' storage images to one stage of its pipeline
// layout, which limits them. Only where one of them is an array: other programs were accepted
// without this check.
[[nodiscard]] inline bool FitsStorageImageStageLimit(std::span<const Shader::Info* const> programs,
                                                     u32 stage_limit) noexcept {
    std::size_t images{};
    bool has_array{};
    for (const Shader::Info* const info : programs) {
        images += std::size_t{Shader::NumDescriptors(info->image_descriptors)} +
                  Shader::NumDescriptors(info->image_buffer_descriptors);
        has_array |= std::ranges::any_of(info->image_descriptors,
                                         [](const auto& desc) { return desc.count > 1; });
    }
    return !has_array || images <= stage_limit;
}

} // namespace Vulkan
