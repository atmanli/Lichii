// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <optional>
#include "common/settings_enums.h"

namespace VideoCommon::DlssMode {

using Quality = Settings::NvidiaDlssQuality;

struct Extent {
    u32 width;
    u32 height;

    bool operator==(const Extent&) const = default;
};

struct Range {
    Extent min;
    Extent max;
};

constexpr bool Fits(Extent render, Extent output, Quality mode, Range range) {
    return render.width != 0 && render.height != 0 && output.width != 0 && output.height != 0 &&
           render.width >= range.min.width && render.width <= range.max.width &&
           render.height >= range.min.height && render.height <= range.max.height &&
           (mode != Quality::Native ||
            (render.width == output.width && render.height == output.height));
}

constexpr Quality Preferred(Extent render, Extent output) {
    const float ratio =
        output.width ? static_cast<float>(render.width) / static_cast<float>(output.width) : 0.0f;
    if (ratio >= 0.99f) {
        return Quality::Native;
    }
    if (ratio >= 0.65f) {
        return Quality::Quality;
    }
    if (ratio >= 0.57f) {
        return Quality::Balanced;
    }
    if (ratio >= 0.49f) {
        return Quality::Performance;
    }
    return Quality::UltraPerformance;
}

struct Selection {
    std::optional<Quality> mode;
    std::optional<Range> requested_range;
    bool fallback{};
};

template <typename Query>
Selection Select(Quality requested, Extent render, Extent output, Query&& query) {
    std::optional<Range> requested_range;
    if (requested != Quality::Automatic) {
        requested_range = query(requested);
        if (requested_range && Fits(render, output, requested, *requested_range)) {
            return {requested, requested_range, false};
        }
    }
    const auto preferred = Preferred(render, output);
    for (const auto mode : {preferred, Quality::Quality, Quality::Balanced, Quality::Performance,
                            Quality::UltraPerformance, Quality::Native}) {
        if (const auto range = query(mode); range && Fits(render, output, mode, *range)) {
            return {mode, requested_range, requested != Quality::Automatic};
        }
    }
    return {std::nullopt, requested_range, requested != Quality::Automatic};
}

/// Ocarina's LDR input can change every frame. NGX's ranges depend on the output and
/// preset, not the input. Only cache successful queries so a temporary failure can recover.
class OcarinaRanges {
public:
    template <typename Query>
    Selection Choose(Quality requested, Settings::NvidiaDlssPreset preset, Extent render,
                     Extent output, Query&& query) {
        if (output != last_output || preset != last_preset) {
            ranges = {};
            last_output = output;
            last_preset = preset;
        }
        std::array<bool, ModeCount> tried{};
        return Select(requested, render, output, [&](Quality mode) -> std::optional<Range> {
            const auto index = static_cast<u32>(mode);
            if (index >= ModeCount) {
                return std::nullopt;
            }
            auto& range = ranges[index];
            if (!range && !tried[index]) {
                tried[index] = true;
                range = query(mode);
            }
            return range;
        });
    }

private:
    static constexpr u32 ModeCount = static_cast<u32>(Quality::UltraPerformance) + 1;
    Extent last_output{};
    Settings::NvidiaDlssPreset last_preset{};
    std::array<std::optional<Range>, ModeCount> ranges{};
};

} // namespace VideoCommon::DlssMode
