// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef _WIN32

#include <memory>
#include <optional>
#include <string>

#include <windows.h>

#include <catch2/catch_test_macros.hpp>

#include "common/host_memory.h"
#include "common/settings.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/renderer_vulkan/nvn/nvn_host_import.h"

namespace {

constexpr size_t PageSize = 0x1000;

MEMORY_BASIC_INFORMATION Query(const u8* page) {
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(page, &info, sizeof(info)) == sizeof(info));
    return info;
}

/// A device as the direct NVN path asks for it: only then does it enable host imports.
struct DirectVulkan {
    DirectVulkan() {
        Settings::SetCurrentProgramIsSwitch2(true);
        Settings::SetNvnFallbackReason({});
        Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);
        vulkan.emplace();
    }

    struct SavedSettings {
        ~SavedSettings() {
            Settings::SetCurrentProgramIsSwitch2(switch2);
            Settings::SetNvnFallbackReason(fallback);
            Settings::values.graphics_path.SetValue(path);
        }
        decltype(Settings::CurrentProgramIsSwitch2()) switch2 = Settings::CurrentProgramIsSwitch2();
        decltype(Settings::GetNvnFallbackReason()) fallback = Settings::GetNvnFallbackReason();
        Settings::GraphicsPath path = Settings::values.graphics_path.GetValue();
    } saved;
    std::optional<NvnTest::HeadlessVulkan> vulkan;
};

} // Anonymous namespace

TEST_CASE("NVN host import: a view for the driver ends with the range it was asked for",
          "[nvn][host_import]") {
    constexpr size_t Backing = 0x400000;
    auto memory = std::make_unique<Common::HostMemory>(Backing, 0x100000);
    u8* const base = memory->BackingBasePointer();
    REQUIRE(base != nullptr);
    REQUIRE(memory->CommitBacking(0, Backing));
    // Not at a multiple of 64 KiB, where views start.
    constexpr size_t Offset = 0x13000;
    constexpr size_t Size = 0x5000;
    Common::ImportView view = memory->MapImportView(base + Offset, Size);
    REQUIRE(view != nullptr);
    const auto info = Query(view.get());
    CHECK(info.State == MEM_COMMIT);
    CHECK(info.Protect == PAGE_READWRITE);
    CHECK(info.RegionSize == Size);
    // The pages are the same in both views.
    base[Offset] = 0x5A;
    CHECK(view.get()[0] == 0x5A);
    view.get()[Size - 1] = 0xA5;
    CHECK(base[Offset + Size - 1] == 0xA5);

    CHECK(memory->MapImportView(base + Backing - PageSize, PageSize) != nullptr);
    CHECK(memory->MapImportView(base + Backing - PageSize, 2 * PageSize) == nullptr);
    CHECK(memory->MapImportView(base - PageSize, PageSize) == nullptr);
    CHECK(memory->MapImportView(base, 0) == nullptr);

    // It outlives the memory it came from, and goes away with its owner.
    memory.reset();
    CHECK(view.get()[0] == 0x5A);
    const u8* const old = view.get();
    view.reset();
    CHECK(Query(old).State == MEM_FREE);
}

TEST_CASE("NVN host import: a range with a hole in its memory is refused", "[nvn][host_import]") {
    const DirectVulkan direct;
    const Vulkan::Device& device = *direct.vulkan->device;
    const Vulkan::Nvn::HostImporter importer{device, device.GetAllocator()};
    if (!importer.Available()) {
        SKIP("No VK_EXT_external_memory_host");
    }
    constexpr size_t Granule = 0x10000;
    Common::HostMemory memory{64 * Granule, 0x400000};
    u8* const base = memory.BackingBasePointer();
    REQUIRE(base != nullptr);
    if (memory.UncommittedBytes(0, 64 * Granule) == 0) {
        SKIP("Needs a reserved section");
    }
    // The second granule has no memory.
    REQUIRE(memory.CommitBacking(0, Granule));
    REQUIRE(memory.CommitBacking(2 * Granule, Granule));

    constexpr VkBufferUsageFlags Usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    std::string error;
    Vulkan::Nvn::ImportedBuffer buffer;
    CHECK(importer.Import(base, 3 * Granule, &memory, Usage, buffer, error) ==
          VK_ERROR_OUT_OF_HOST_MEMORY);
    CHECK(error == "part of the guest memory is not committed yet, import not tried");
    Vulkan::Nvn::ImportedChunk chunk;
    chunk.pin_memory = &memory;
    error.clear();
    CHECK(importer.ImportChunk(base, 3 * Granule, Usage, chunk, error) ==
          VK_ERROR_OUT_OF_HOST_MEMORY);
    CHECK(error == "part of the guest memory is not committed yet, import not tried");
    CHECK(Query(base + Granule).State == MEM_RESERVE);

    // The parts with memory still import, and the whole does once it has its memory.
    CHECK(importer.Import(base, Granule, &memory, Usage, buffer, error) == VK_SUCCESS);
    REQUIRE(memory.CommitBacking(0, 3 * Granule));
    CHECK(importer.ImportChunk(base, 3 * Granule, Usage, chunk, error) == VK_SUCCESS);
}

#endif
