// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <ff4/session.hpp>
#include <stdexcept>

namespace fg4 {
inline ff4::Session::Range outputRange(uint32_t multiplier, bool dual, uint32_t bank, ff4::Step step) {
    // The bank stride belongs to the session, even when this pair only needs one output.
    const auto stride = multiplier - 1;
    const auto first = dual ? bank * stride : 0;
    switch (step) {
    case ff4::Step::seed:
    case ff4::Step::advance:
        return {0, 0};
    case ff4::Step::interpolate:
        return {first, stride};
    case ff4::Step::midpoint:
        return {first, 1};
    }
    throw std::invalid_argument("Invalid interpolation step");
}
} // namespace fg4
