// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>
#include "common/fs/path_util.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "tests/common/temp_dir.h"

TEST_CASE("PlaceholderCache refuses a size over the free space", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-placeholder-size"};
    FileSys::RealVfsFilesystem real;
    const auto root =
        real.OpenDirectory(Common::FS::PathToUTF8String(temp.Path()), FileSys::OpenMode::ReadWrite);
    REQUIRE(root);
    const FileSys::PlaceholderCache cache{root};

    // Far more than any test machine has free.
    constexpr u64 TooBig = 1ULL << 62;

    FileSys::NcaID too_big{};
    too_big.fill(0x11);
    CHECK_FALSE(cache.Create(too_big, TooBig));
    CHECK_FALSE(cache.Create(too_big, ~0ULL));
    // A refused create leaves no file behind.
    CHECK_FALSE(cache.Exists(too_big));

    FileSys::NcaID id{};
    id.fill(0x22);
    REQUIRE(cache.Create(id, 16));
    CHECK(cache.Size(id) == 16);

    CHECK_FALSE(cache.SetSize(id, TooBig));
    CHECK_FALSE(cache.SetSize(id, ~0ULL));
    CHECK(cache.Size(id) == 16);

    CHECK(cache.SetSize(id, 64));
    CHECK(cache.Size(id) == 64);
    CHECK(cache.SetSize(id, 8));
    CHECK(cache.Size(id) == 8);
}
