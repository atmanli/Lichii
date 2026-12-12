// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <random>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/common_types.h"
#include "frontend_common/data_manager.h"

namespace {

using FrontendCommon::DataManager::DataDir;
using FrontendCommon::DataManager::DataDirSize;
using FrontendCommon::DataManager::GetDataDirString;
using FrontendCommon::DataManager::ReadableBytesSize;

TEST_CASE("Readable byte sizes pick a unit that exists", "[frontend_common]") {
    // The unit index clamped to units.size() instead of the last entry, so a big enough size
    // read past the end of the unit names.
    CHECK(ReadableBytesSize(0) == "0 B");
    CHECK(ReadableBytesSize(999) == "999.0 B");
    CHECK(ReadableBytesSize(1000) == "1.0 KB");
    CHECK(ReadableBytesSize(2'500) == "2.5 KB");
    CHECK(ReadableBytesSize(1'500'000) == "1.5 MB");
    CHECK(ReadableBytesSize(1'000'000'000'000'000ULL) == "1.0 PB");
    CHECK(ReadableBytesSize(1'000'000'000'000'000'000ULL) == "1000.0 PB");
    CHECK(ReadableBytesSize(UINT64_MAX) == "18446.7 PB");
}

TEST_CASE("A data directory size shrugs off entries that vanish", "[frontend_common]") {
    // The size runs on a worker while games write inside these folders. Every entry query
    // threw on a race: a file that was there when the walk started and gone when its size was
    // read ended the session. A broken link is that race held still.
    const auto original = Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir);
    std::error_code make_error;
    std::filesystem::create_directories(original, make_error);
    const auto directory = std::filesystem::temp_directory_path() /
                           fmt::format("lichii-data-size-{}", std::random_device{}());
    const auto sub = directory / "sub";
    REQUIRE(std::filesystem::create_directories(sub));
    Common::FS::SetEdenPath(Common::FS::EdenPath::ShaderDir, directory);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::ShaderDir, original);
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    };

    {
        std::ofstream first(directory / "a.bin", std::ios::binary);
        first << std::string(100, 'a');
    }
    {
        std::ofstream second(sub / "b.bin", std::ios::binary);
        second << std::string(50, 'b');
    }
    REQUIRE(DataDirSize(DataDir::Shaders) == 150);

    // A link to nothing: asking it for a size always fails, like the raced-away file does.
    std::filesystem::create_symlink(sub / "not-there.bin", sub / "gone.bin");
    CHECK(DataDirSize(DataDir::Shaders) == 150);
}

TEST_CASE("Asking for a data directory that can't be made still answers", "[frontend_common]") {
    // Creating the folder used the throwing overload, so a stray file where a folder belongs
    // (or any other creation failure) ended the session instead of just leaving the folder
    // unmade.
    const auto original = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
    std::error_code make_error;
    std::filesystem::create_directories(original, make_error);
    const auto directory = std::filesystem::temp_directory_path() /
                           fmt::format("lichii-data-dir-{}", std::random_device{}());
    REQUIRE(std::filesystem::create_directories(directory));
    Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, directory);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, original);
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    };

    // The save walk starts at <SaveDir>/user: put a plain file there so no folder can grow.
    {
        std::ofstream blocker(directory / "user", std::ios::binary);
        blocker << "not a folder";
    }

    const std::string wanted =
        (directory / "user" / "save" / "0000000000000000" / "1234").string();
    std::string answered;
    CHECK_NOTHROW(answered = GetDataDirString(DataDir::Saves, "1234"));
    CHECK(answered == wanted);
}

} // namespace
