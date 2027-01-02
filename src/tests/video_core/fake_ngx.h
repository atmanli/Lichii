// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A stand-in for the NGX library of NVIDIA's driver (fake_ngx.cpp builds it): it answers as a test
// tells it to and keeps what it is given.

#pragma once

#include <functional>
#include <map>
#include <string>
#include <variant>
#include <vector>

#include "video_core/vulkan_common/ngx.h"

namespace Tests {

using NgxValue = std::variant<unsigned long long, float, double, unsigned int, int, void*>;
using NgxValues = std::map<std::string, NgxValue>;

struct FakeNgx {
    struct Evaluation {
        NgxValues values;
        Vulkan::Ngx::ImageResource color;
        Vulkan::Ngx::ImageResource depth;
        Vulkan::Ngx::ImageResource motion;
        Vulkan::Ngx::ImageResource output;
    };

    // Its answers
    std::vector<const char*> device_extensions;
    Vulkan::Ngx::Result init_result = 1;
    Vulkan::Ngx::Result create_result = 1;
    Vulkan::Ngx::Result evaluate_result = 1;
    int available = 1;
    std::function<void()> releasing; ///< Called before a feature goes

    // What it was given
    u32 questions{}; ///< For its extensions, which comes before everything else
    u32 starts{};
    u32 shutdowns{};
    std::wstring data_path;
    std::vector<std::wstring> paths;
    std::vector<NgxValues> created;
    std::vector<Evaluation> evaluations;
    int features{};   ///< Made and not released yet
    int parameters{}; ///< Handed out and not destroyed yet
};

/// What a successful evaluation fills its output with.
inline constexpr VkClearColorValue FAKE_NGX_COLOR{.float32 = {0.25f, 0.5f, 0.75f, 1.0f}};

} // namespace Tests
