// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace Vulkan {
struct FxaaCropInput {
    bool fsr_soft, applet, post_process, accelerated, native_tiling, transformed;
    bool frame_gen, hdr_convert, opaque;
    uint32_t width, height, source_width, source_height;
    float left, top, right, bottom;
};
struct FxaaCropArea { uint32_t width, height; };

inline std::optional<FxaaCropArea> GetFxaaCrop(const FxaaCropInput& in) {
    if (!in.fsr_soft || in.applet || in.post_process || !in.accelerated ||
        !in.native_tiling || in.transformed || in.frame_gen || in.hdr_convert || !in.opaque ||
        !in.width || !in.height || in.width != in.source_width || in.height != in.source_height ||
        in.left != 0.0f || in.top != 0.0f || !std::isfinite(in.right) ||
        !std::isfinite(in.bottom) || in.right <= 0.0f || in.right >= 1.0f ||
        in.bottom <= 0.0f || in.bottom >= 1.0f) {
        return std::nullopt;
    }
    const auto edge = [](float fraction, uint32_t size) {
        return static_cast<uint32_t>(std::min(static_cast<double>(size),
               std::ceil(static_cast<double>(fraction) * size) + 4.0));
    };
    const FxaaCropArea area{edge(in.right, in.width), edge(in.bottom, in.height)};
    if (area.width == in.width && area.height == in.height) return std::nullopt;
    return area;
}
} // namespace Vulkan
