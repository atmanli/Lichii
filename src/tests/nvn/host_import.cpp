// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include <windows.h>
// After windows.h.
#include <psapi.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/host_memory.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "tests/common/host_memory_test_access.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/renderer_vulkan/nvn/nvn_host_import.h"

namespace {

constexpr size_t PageSize = 0x1000;

MEMORY_BASIC_INFORMATION Query(const u8* page) {
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(page, &info, sizeof(info)) == sizeof(info));
    return info;
}

bool IsResident(const u8* page) {
    PSAPI_WORKING_SET_EX_INFORMATION info{};
    info.VirtualAddress = const_cast<u8*>(page);
    REQUIRE(QueryWorkingSetEx(GetCurrentProcess(), &info, sizeof(info)));
    return info.VirtualAttributes.Valid != 0;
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

TEST_CASE("NVN host import: pages that can't be read are left as they are", "[nvn][host_import]") {
    constexpr size_t Pages = 8;
    auto* const base =
        static_cast<u8*>(VirtualAlloc(nullptr, Pages * PageSize, MEM_RESERVE, PAGE_NOACCESS));
    REQUIRE(base != nullptr);
    SCOPE_EXIT {
        VirtualFree(base, 0, MEM_RELEASE);
    };
    const auto page = [&](size_t index) { return base + index * PageSize; };
    // Page 3 has no memory.
    REQUIRE(VirtualAlloc(page(0), 3 * PageSize, MEM_COMMIT, PAGE_READWRITE) != nullptr);
    REQUIRE(VirtualAlloc(page(4), 4 * PageSize, MEM_COMMIT, PAGE_READWRITE) != nullptr);
    DWORD old{};
    REQUIRE(VirtualProtect(page(1), PageSize, PAGE_READWRITE | PAGE_GUARD, &old));
    REQUIRE(VirtualProtect(page(5), PageSize, PAGE_NOACCESS, &old));
    REQUIRE(VirtualProtect(page(6), PageSize, PAGE_READONLY, &old));
    REQUIRE_FALSE(IsResident(page(7)));

    Vulkan::Nvn::HostImporter::MakeResident(base, Pages * PageSize, nullptr);

    CHECK(Query(page(1)).Protect == (PAGE_READWRITE | PAGE_GUARD));
    CHECK(Query(page(3)).State == MEM_RESERVE);
    CHECK(Query(page(5)).Protect == PAGE_NOACCESS);
    // The others are resident, also those after a page that can't be read.
    for (const size_t index : std::array<size_t, 5>{0, 2, 4, 6, 7}) {
        CAPTURE(index);
        CHECK(IsResident(page(index)));
    }
}

TEST_CASE("NVN host import: guest pages without read access keep it that way",
          "[nvn][host_import]") {
    Common::HostMemory memory{0x100000, 0x100000};
    u8* const base = memory.VirtualBasePointer();
    REQUIRE(base != nullptr);
    memory.Map(0, 0, 4 * PageSize, Common::MemoryPermission::ReadWrite, false);
    std::fill_n(base, 4 * PageSize, u8{0x5A});
    memory.Protect(PageSize, PageSize, Common::MemoryPermission{});
    REQUIRE(Query(base + PageSize).Protect == PAGE_NOACCESS);

    Vulkan::Nvn::HostImporter::MakeResident(base, 4 * PageSize, &memory);

    CHECK(Query(base + PageSize).Protect == PAGE_NOACCESS);
    CHECK(IsResident(base));
    CHECK(IsResident(base + 3 * PageSize));
    memory.Protect(PageSize, PageSize, Common::MemoryPermission::ReadWrite);
    CHECK(base[PageSize] == 0x5A);
}

TEST_CASE("NVN host import: mapping a view for the driver commits nothing", "[nvn][host_import]") {
    constexpr size_t Backing = 0x400000;
    Common::HostMemory memory{Backing, 0x100000};
    u8* const base = memory.BackingBasePointer();
    REQUIRE(base != nullptr);
    const size_t uncommitted = memory.UncommittedBytes(0, Backing);
    if (uncommitted == 0) {
        SKIP("Needs a reserved section");
    }
    const Common::ImportView view = memory.MapImportView(base, 0x20000);
    REQUIRE(view != nullptr);
    Vulkan::Nvn::HostImporter::MakeResident(base, 0x20000, &memory);
    CHECK(Query(view.get()).State == MEM_RESERVE);
    CHECK(Query(base).State == MEM_RESERVE);
    CHECK(memory.UncommittedBytes(0, Backing) == uncommitted);
}

TEST_CASE("NVN host import: the pages are resident at the address the driver gets",
          "[nvn][host_import]") {
    // Without fastmem there is no view, and the driver gets the address in the backing.
    const bool fastmem = GENERATE(true, false);
    CAPTURE(fastmem);
    std::optional<Common::HostMemoryTestAccess> allocations;
    if (!fastmem) {
        allocations.emplace(false);
    }
    constexpr size_t Backing = 0x10000;
    constexpr size_t Pages = 5;
    Common::HostMemory memory{Backing, 0x400000};
    u8* const base = memory.BackingBasePointer();
    REQUIRE(base != nullptr);
    REQUIRE(memory.CommitBacking(0, Backing));
    const u8* const ptr = base + 3 * PageSize;

    const Common::ImportView view =
        Vulkan::Nvn::HostImporter::MapResident(ptr, Pages * PageSize, &memory);

    REQUIRE((view != nullptr) == fastmem);
    const u8* const import_ptr = view ? view.get() : ptr;
    for (size_t index = 0; index < Pages; ++index) {
        CAPTURE(index);
        CHECK(IsResident(import_ptr + index * PageSize));
        // One pass over the pages is enough.
        CHECK(IsResident(ptr + index * PageSize) == !fastmem);
    }
}

TEST_CASE("NVN host import: the GPU and the CPU see the same bytes", "[nvn][host_import]") {
    const DirectVulkan direct;
    const Vulkan::Device& device = *direct.vulkan->device;
    const Vulkan::Nvn::HostImporter importer{device, device.GetAllocator()};
    if (!importer.Available()) {
        SKIP("No VK_EXT_external_memory_host");
    }
    // Memory with fastmem has views for the driver. The other kind has none, and is imported at the
    // address given.
    const bool fastmem = GENERATE(true, false);
    CAPTURE(fastmem);
    std::optional<Common::HostMemoryTestAccess> allocations;
    if (!fastmem) {
        allocations.emplace(false);
    }
    // The allocations without fastmem are of 64 KiB.
    const size_t backing = fastmem ? 0x400000 : 0x10000;
    Common::HostMemory memory{backing, 0x400000};
    u8* const base = memory.BackingBasePointer();
    REQUIRE(base != nullptr);
    REQUIRE(memory.CommitBacking(0, backing));

    const size_t size = fastmem ? 0x11000 : 0x5000;
    u8* const source = base + 0x3000;
    u8* const target = base + (fastmem ? 0x203000 : 0x9000);
    if (!importer.IsAligned(source, size) || !importer.IsAligned(target, size)) {
        SKIP("The driver imports larger blocks than the pages of this test");
    }
    REQUIRE((memory.MapImportView(source, size) != nullptr) == fastmem);
    constexpr VkBufferUsageFlags Usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    std::string error;
    Vulkan::Nvn::ImportedBuffer from;
    REQUIRE(importer.Import(source, size, &memory, Usage, from, error) == VK_SUCCESS);
    Vulkan::Nvn::ImportedChunk chunk;
    chunk.pin_memory = &memory;
    REQUIRE(importer.ImportChunk(target, size, Usage, chunk, error) == VK_SUCCESS);
    Vulkan::vk::Buffer to;
    REQUIRE(importer.CreateBufferInChunk(chunk, 0, size, Usage, to, error) == VK_SUCCESS);
    CHECK((from.view != nullptr) == fastmem);
    CHECK((chunk.view != nullptr) == fastmem);
    CHECK(chunk.host == target);

    const Vulkan::vk::Device& logical = device.GetLogical();
    const Vulkan::vk::CommandPool pool = logical.CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    for (const bool trim : {false, true}) {
        CAPTURE(trim);
        // Written and read through the guest memory's own view, copied by the GPU.
        std::vector<u8> bytes(size);
        std::iota(bytes.begin(), bytes.end(), static_cast<u8>(trim ? 3 : 1));
        std::ranges::copy(bytes, source);
        std::fill_n(target, size, u8{});
        if (trim) {
            // Takes every page it can out of the working set.
            REQUIRE(SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                                             static_cast<SIZE_T>(-1)));
        }
        const Vulkan::vk::CommandBuffers buffers = pool.Allocate(1);
        const VkCommandBuffer raw = buffers[0];
        const Vulkan::vk::CommandBuffer cmd{raw, device.GetDispatchLoader()};
        cmd.Begin({
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            .pInheritanceInfo = nullptr,
        });
        cmd.CopyBuffer(*from.buffer, *to, VkBufferCopy{0, 0, size});
        const VkMemoryBarrier to_host{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, to_host,
                            {}, {});
        cmd.End();
        const Vulkan::vk::Fence fence = logical.CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
        REQUIRE(device.GetGraphicsQueue().Submit(
                    VkSubmitInfo{
                        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .pNext = nullptr,
                        .waitSemaphoreCount = 0,
                        .pWaitSemaphores = nullptr,
                        .pWaitDstStageMask = nullptr,
                        .commandBufferCount = 1,
                        .pCommandBuffers = &raw,
                        .signalSemaphoreCount = 0,
                        .pSignalSemaphores = nullptr,
                    },
                    *fence) == VK_SUCCESS);
        REQUIRE(fence.Wait() == VK_SUCCESS);
        CHECK(std::equal(bytes.begin(), bytes.end(), target));
    }
}

#endif
