// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/fs/fs_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/loader/nro.h"
#include "core/memory.h"
#include "tests/common/temp_dir.h"
#include "tests/core/system_test_context.h"

namespace {

void Put32(std::vector<u8>& out, std::size_t offset, u32 value) {
    std::memcpy(out.data() + offset, &value, sizeof(value));
}

void PutString(std::vector<u8>& out, std::size_t offset, std::string_view text) {
    std::memcpy(out.data() + offset, text.data(), text.size());
}

// An NRO of 0x2800 bytes, not page aligned: .text, .rodata and .data of a page each, the last
// one ending at the NRO's size, a marker at the start of each and at the end of the NRO, and
// 0x100 bytes after it that are not part of the NRO.
std::vector<u8> MakeNro(u32 bss_size) {
    std::vector<u8> bytes(0x2900, 0x5A);
    std::fill(bytes.begin(), bytes.begin() + 0x2800, u8{0});
    Put32(bytes, 0x10, Common::MakeMagic('N', 'R', 'O', '0'));
    Put32(bytes, 0x18, 0x2800);
    const u32 segments[3][2] = {{0, 0x1000}, {0x1000, 0x1000}, {0x2000, 0x800}};
    for (std::size_t i = 0; i < 3; ++i) {
        Put32(bytes, 0x20 + i * 8, segments[i][0]);
        Put32(bytes, 0x24 + i * 8, segments[i][1]);
    }
    Put32(bytes, 0x38, bss_size);
    PutString(bytes, 0x1000, "rodata");
    PutString(bytes, 0x2000, "data");
    PutString(bytes, 0x27FC, "tail");
    return bytes;
}

// Sets the program arguments for the scope.
class ProgramArguments {
public:
    explicit ProgramArguments(std::string arguments)
        : saved{Settings::values.program_args.GetValue()} {
        Settings::values.program_args.SetValue(std::move(arguments));
    }
    ~ProgramArguments() {
        Settings::values.program_args.SetValue(saved);
    }

private:
    std::string saved;
};

// Loads `nro` into a new process of an initialised kernel and reads back `size` bytes of its
// image; empty if it did not load.
std::vector<u8> Load(std::vector<u8> nro, std::size_t size) {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    Loader::AppLoader_NRO loader{
        std::make_shared<FileSys::VectorVfsFile>(std::move(nro), "test.nro")};
    if (loader.Load(process, system).first != Loader::ResultStatus::Success) {
        return {};
    }
    std::vector<u8> image(size);
    process.GetMemory().ReadBlock(process.GetEntryPoint(), image.data(), image.size());
    return image;
}

std::string_view At(const std::vector<u8>& image, std::size_t offset, std::size_t size) {
    return {reinterpret_cast<const char*>(image.data()) + offset, size};
}

} // Anonymous namespace

TEST_CASE("NRO whose size is not page aligned loads with a zero tail", "[core][loader]") {
    const ProgramArguments arguments{""};
    const auto image = Load(MakeNro(0x1000), 0x4000);
    REQUIRE(image.size() == 0x4000);
    CHECK(At(image, 0x1000, 6) == "rodata");
    CHECK(At(image, 0x2000, 4) == "data");
    CHECK(At(image, 0x27FC, 4) == "tail");
    // The bytes after the NRO's size are not copied: the page's tail and .bss are zero.
    for (std::size_t offset = 0x2800; offset < 0x4000; ++offset) {
        if (image[offset] != 0) {
            FAIL("non-zero byte at " << offset);
        }
    }
}

TEST_CASE("NRO loads with program arguments after its image", "[core][loader]") {
    const ProgramArguments arguments{"--flag"};
    // The image is 0x3000 bytes and .bss 0x1000; the configuration's four 0x18 byte entries
    // come next, then argv.
    constexpr std::size_t argv_offset = 0x4000 + 4 * 0x18;
    const auto image = Load(MakeNro(0x1000), argv_offset + 0x40);
    REQUIRE(!image.empty());
    CHECK(At(image, argv_offset, 33) ==
          std::string_view("sdmc:/switch/homebrew.nro --flag\0", 33));
}

TEST_CASE("NRO loader refuses a damaged NRO", "[core][loader]") {
    const ProgramArguments arguments{""};
    auto nro = MakeNro(0);
    Put32(nro, 0x18, 0x10000); // a size larger than the file
    CHECK(Load(std::move(nro), 0x10).empty());
}

TEST_CASE("NRO on the emulated SD card gets its path there as argv[0]", "[core][loader]") {
    const std::filesystem::path sdmc{"/nro-test/sdmc"};
    const auto game = sdmc / "switch" / "game" / "game.nro";
    CHECK(Loader::MakeNroArgv(game, sdmc, "") == "sdmc:/switch/game/game.nro");
    CHECK(Loader::MakeNroArgv(game, sdmc / "", "") == "sdmc:/switch/game/game.nro");
    CHECK(Loader::MakeNroArgv(game, sdmc, "--flag") == "sdmc:/switch/game/game.nro --flag");
    CHECK(Loader::MakeNroArgv(sdmc / "my game.nro", sdmc, "--flag") ==
          "\"sdmc:/my game.nro\" --flag");
    CHECK(Loader::MakeNroArgv(sdmc / "my\tgame.nro", sdmc, "") == "\"sdmc:/my\tgame.nro\"");
}

TEST_CASE("NRO path that libnx would split is not passed", "[core][loader]") {
    const std::filesystem::path sdmc{"/nro-test/sdmc"};
    CHECK(Loader::MakeNroArgv(sdmc / "my\" game.nro", sdmc, "").empty());
    CHECK(Loader::MakeNroArgv(sdmc / "my\" game.nro", sdmc, "--flag") ==
          "sdmc:/switch/homebrew.nro --flag");
    // Without a space the quote is an ordinary character.
    CHECK(Loader::MakeNroArgv(sdmc / "my\"game.nro", sdmc, "") == "sdmc:/my\"game.nro");
}

TEST_CASE("NRO in a linked folder keeps its path on the emulated SD card", "[core][loader]") {
    namespace fs = std::filesystem;
    const Tests::TempDir temp{"lichii-nro-link"};
    const auto sdmc = temp / "sdmc";
    fs::create_directories(sdmc / "switch");
    fs::create_directories(temp / "games");
    std::error_code error;
    fs::create_directory_symlink(temp / "games", sdmc / "switch" / "game", error);
    if (!error) {
        fs::create_directory_symlink(sdmc, temp / "card", error);
    }
    if (error) {
        SKIP("This system cannot make a folder link");
    }
    CHECK(Loader::MakeNroArgv(sdmc / "switch" / "game" / "game.nro", sdmc, "") ==
          "sdmc:/switch/game/game.nro");
    // The card itself, reached by another name.
    CHECK(Loader::MakeNroArgv(temp / "card" / "switch" / "game.nro", sdmc, "") ==
          "sdmc:/switch/game.nro");
    CHECK(Loader::MakeNroArgv(temp / "games" / "game.nro", sdmc, "").empty());
    CHECK(Loader::MakeNroArgv(sdmc / ".." / "games" / "game.nro", sdmc, "").empty());
}

TEST_CASE("NRO opened by a relative path gets its path on the SD card", "[core][loader]") {
    namespace fs = std::filesystem;
    const Tests::TempDir temp{"lichii-nro-relative"};
    const auto sdmc = temp / "sdmc";
    fs::create_directories(sdmc / "switch");
    std::ofstream{sdmc / "game.nro"} << "nro";
    std::ofstream{sdmc / "switch" / "game.nro"} << "nro";

    const auto old_directory = fs::current_path();
    SCOPE_EXIT {
        std::error_code error;
        fs::current_path(old_directory, error);
    };
    fs::current_path(sdmc);

    const auto vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    const auto argv = [&](const std::string& path) {
        const auto file = Core::GetGameFileFromPath(vfs, path);
        REQUIRE(file);
        return Loader::MakeNroArgv(Common::FS::ToU8String(file->GetFullPath()), sdmc, "");
    };
    CHECK(argv("game.nro") == "sdmc:/game.nro");
    const auto folder = Core::GetGameFileFromPath(vfs, "game.nro")->GetContainingDirectory();
    REQUIRE(folder);
    CHECK(folder->GetFile("game.nro"));
    CHECK(argv("./game.nro") == "sdmc:/game.nro");
    CHECK(argv("switch/game.nro") == "sdmc:/switch/game.nro");
    CHECK(argv("switch/../game.nro") == "sdmc:/game.nro");
}

TEST_CASE("NRO outside the emulated SD card gets a path only before arguments", "[core][loader]") {
    const std::filesystem::path sdmc{"/nro-test/sdmc"};
    for (const char* const nro : {"/nro-test/game.nro", "/nro-test/sdmc2/game.nro", "/game.nro"}) {
        CHECK(Loader::MakeNroArgv(nro, sdmc, "").empty());
        CHECK(Loader::MakeNroArgv(nro, sdmc, "--flag") == "sdmc:/switch/homebrew.nro --flag");
    }
}
