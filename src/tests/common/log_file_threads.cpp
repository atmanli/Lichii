// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "tests/common/temp_dir.h"

// One process per test case: the log backend is made once per process.
TEST_CASE("Lines logged from several threads all reach the log file whole",
          "[common][logging]") {
    const Tests::TempDir dir{"lichii-log-threads-test"};
    Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, dir.Path());
    Common::Log::Initialize();
    Common::Log::Start();

    constexpr int Threads = 4;
    constexpr int Lines = 2000;
    std::vector<std::thread> threads;
    for (int thread = 0; thread < Threads; ++thread) {
        threads.emplace_back([thread] {
            for (int line = 0; line < Lines; ++line) {
                LOG_INFO(Log, "log threads marker {} {}", thread, line);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    Common::Log::Flush();

    std::ifstream in{Common::Log::FilePath(), std::ios::binary};
    int found = 0;
    for (std::string text; std::getline(in, text);) {
        found += text.find("log threads marker ") != std::string::npos;
    }
    CHECK(found == Threads * Lines);
}
