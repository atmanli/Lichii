// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>

namespace InputCommon::JoyCon2LinkWire {

// J2LK v1, 52 little-endian bytes: magic, version, side (0=L, 1=R), flags,
// reserved, monotonic us, native button mask, stick XY, gyro XYZ, accel XYZ.
// Flag 0 means connected; flag 1 means motion is present. Motion is already
// in the native input engine's body frame, in turns/s and g.
struct Report {
    std::uint8_t side{};
    bool connected{};
    bool has_motion{};
    std::uint64_t timestamp{};
    std::uint32_t buttons{};
    std::array<float, 8> axes{};
};

inline std::optional<Report> Decode(std::span<const std::uint8_t> bytes) {
    if (bytes.size() != 52 || bytes[0] != 'J' || bytes[1] != '2' ||
        bytes[2] != 'L' || bytes[3] != 'K' || bytes[4] != 1 || bytes[5] > 1 ||
        bytes[6] > 3 || bytes[7] != 0) {
        return std::nullopt;
    }
    const auto word = [&](std::size_t at) {
        return std::uint32_t{bytes[at]} | (std::uint32_t{bytes[at + 1]} << 8) |
               (std::uint32_t{bytes[at + 2]} << 16) | (std::uint32_t{bytes[at + 3]} << 24);
    };
    Report report{
        .side = bytes[5],
        .connected = (bytes[6] & 1) != 0,
        .has_motion = (bytes[6] & 2) != 0,
        .timestamp = std::uint64_t{word(8)} | (std::uint64_t{word(12)} << 32),
        .buttons = word(16),
    };
    for (std::size_t i = 0; i < report.axes.size(); ++i) {
        report.axes[i] = std::bit_cast<float>(word(20 + i * 4));
        if (!std::isfinite(report.axes[i]) ||
            std::abs(report.axes[i]) > (i < 2 ? 1.0f : 32.0f)) {
            return std::nullopt;
        }
    }
    return report;
}

} // namespace InputCommon::JoyCon2LinkWire