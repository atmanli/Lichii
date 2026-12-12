// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>

namespace Common::JoyCon2LinkOptical {

using Clock = std::chrono::steady_clock;

struct Sample {
    std::uint16_t x{};
    std::uint16_t y{};
    bool on_surface{};
    Clock::time_point received{};
    std::uint64_t sequence{};
};

inline std::mutex mutex;
inline std::array<std::deque<Sample>, 2> samples;
inline std::uint64_t serial{};
inline std::array<Clock::time_point, 2> requested{};

// A short lease covers both mouse services and expires on stop, focus loss or exit.
inline void Request(std::size_t side) {
    std::scoped_lock lock{mutex};
    requested[side] = Clock::now() + std::chrono::milliseconds{160};
}

inline std::uint8_t Requested() {
    std::scoped_lock lock{mutex};
    const auto now = Clock::now();
    return static_cast<std::uint8_t>((requested[0] > now ? 1 : 0) | (requested[1] > now ? 2 : 0));
}

inline int Delta(std::uint16_t previous, std::uint16_t current) {
    const auto wrapped = static_cast<std::uint16_t>(current - previous);
    return wrapped >= 0x8000u ? static_cast<int>(wrapped) - 0x10000 : wrapped;
}

inline bool Receive(std::span<const std::uint8_t> packet) {
    if (packet.size() != 12 || packet[0] != 'J' || packet[1] != '2' || packet[2] != 'L' ||
        packet[3] != 'M' || packet[4] != 1 || packet[5] >= samples.size() ||
        packet[6] > 1 || packet[7] != 0) {
        return false;
    }
    const auto word = [&](std::size_t offset) {
        return static_cast<std::uint16_t>(packet[offset] | (packet[offset + 1] << 8));
    };
    std::scoped_lock lock{mutex};
    auto& history = samples[packet[5]];
    if (history.size() == 16) {
        history.pop_front();
    }
    history.push_back({word(8), word(10), packet[6] != 0, Clock::now(), ++serial});
    return true;
}

inline void Clear(std::size_t side) {
    std::scoped_lock lock{mutex};
    samples[side].clear();
}

// Independent cursors prevent one guest session draining another. Coalesce motion
// within a stroke, preserving the final position before each lift and the next landing.
inline std::optional<Sample> Read(std::size_t side, std::uint64_t* cursor = nullptr) {
    std::scoped_lock lock{mutex};
    const auto& history = samples[side];
    const auto now = Clock::now();
    if (history.empty() || now - history.back().received >= std::chrono::milliseconds{100}) {
        if (cursor) {
            *cursor = 0;
        }
        return std::nullopt;
    }
    if (!cursor) {
        return history.back();
    }
    const Sample* next = nullptr;
    if (*cursor) {
        for (const auto& sample : history) {
            if (sample.sequence <= *cursor || now - sample.received > std::chrono::milliseconds{32}) {
                continue;
            }
            if (next && next->on_surface != sample.on_surface) {
                break;
            }
            next = &sample;
        }
    }
    if (!next) {
        next = &history.back();
    }
    *cursor = next->sequence;
    return *next;
}

} // namespace Common::JoyCon2LinkOptical
