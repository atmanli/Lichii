// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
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
#include "tests/core/jit_codegen_test_env.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/renderer_vulkan/nvn/nvn_host_import.h"

namespace {

using namespace std::chrono_literals;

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

/// Whether condition comes true within a few seconds.
template <typename Condition>
bool Eventually(Condition&& condition) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

std::atomic<bool> g_paused{};
std::atomic<bool> g_resume{};

void PauseHandler() {
    g_paused = true;
    while (!g_resume) {
        std::this_thread::yield();
    }
}

Vulkan::vk::CommandPool MakeCommandPool(const Vulkan::Device& device) {
    return device.GetLogical().CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
}

/// Copies on the GPU, visible to the CPU afterwards, and waits for it.
bool Copy(const Vulkan::Device& device, const Vulkan::vk::CommandPool& pool, VkBuffer from,
          VkBuffer to, size_t size) {
    const Vulkan::vk::CommandBuffers buffers = pool.Allocate(1);
    const VkCommandBuffer raw = buffers[0];
    const Vulkan::vk::CommandBuffer cmd{raw, device.GetDispatchLoader()};
    cmd.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    cmd.CopyBuffer(from, to, VkBufferCopy{0, 0, size});
    const VkMemoryBarrier to_host{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, to_host, {},
                        {});
    cmd.End();
    const Vulkan::vk::Fence fence = device.GetLogical().CreateFence({
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    });
    const VkSubmitInfo submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &raw,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    return device.GetGraphicsQueue().Submit(submit, *fence) == VK_SUCCESS &&
           fence.Wait() == VK_SUCCESS;
}

/// Sees the faults before the guest memory's handler does, and holds back those of one thread.
struct EarlyHandler {
    EarlyHandler() : handle{AddVectoredExceptionHandler(1, &Handle)} {
        REQUIRE(handle != nullptr);
        thread = 0;
        g_paused = false;
        g_resume = false;
    }
    ~EarlyHandler() {
        g_resume = true;
        thread = 0;
        RemoveVectoredExceptionHandler(handle);
    }
    static LONG WINAPI Handle(PEXCEPTION_POINTERS) {
        if (thread.load() == GetCurrentThreadId()) {
            thread = 0;
            PauseHandler();
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    void* handle;
    static inline std::atomic<DWORD> thread{};
};

/// Gets the failed writes of one thread that the guest memory's handler leaves to the next ones,
/// where the process would end, and has them tried again once released.
struct LateHandler {
    LateHandler() : handle{AddVectoredExceptionHandler(0, &Handle)} {
        REQUIRE(handle != nullptr);
        thread = 0;
        writes = 0;
        released = false;
    }
    ~LateHandler() {
        thread = 0;
        RemoveVectoredExceptionHandler(handle);
    }
    static LONG WINAPI Handle(PEXCEPTION_POINTERS info) {
        if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
            thread.load() != GetCurrentThreadId()) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        ++writes;
        while (!released) {
            std::this_thread::yield();
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    void* handle;
    static inline std::atomic<DWORD> thread{};
    static inline std::atomic<int> writes{};
    static inline std::atomic<bool> released{};
};

/// Pauses only the first caller.
std::atomic<bool> g_pause_next{};
void PauseFirst() {
    if (g_pause_next.exchange(false)) {
        PauseHandler();
    }
}

/// Guest memory with the backing at 0x40000 mapped twice, in the middle of larger mappings.
struct GuardedMemory {
    static constexpr size_t Offset = 0x40000;
    static constexpr size_t Size = 0x8000;
    static constexpr size_t First = 0x100000 + Offset;
    static constexpr size_t Second = 0x300000;

    GuardedMemory() {
        REQUIRE(memory.VirtualBasePointer() != nullptr);
        memory.Map(0x100000, 0, 0x100000, Common::MemoryPermission::ReadWrite, false);
        memory.Map(Second, Offset, 0x20000, Common::MemoryPermission::ReadWrite, false);
    }
    Common::ImportGuard Guard() {
        return memory.GuardImport(backing, Size);
    }

    Common::HostMemory memory{0x400000, 0x400000};
    u8* const backing = memory.BackingBasePointer() + Offset;
    u8* const first = memory.VirtualBasePointer() + First;
    u8* const second = memory.VirtualBasePointer() + Second;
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
    Common::HostMemory memory{0x400000, 0x400000};
    u8* const base = memory.BackingBasePointer();
    REQUIRE(base != nullptr);
    REQUIRE(memory.VirtualBasePointer() != nullptr);
    REQUIRE(memory.CommitBacking(0, 0x400000));

    constexpr size_t size = 0x11000;
    u8* const source = base + 0x3000;
    u8* const target = base + 0x203000;
    if (!importer.IsAligned(source, size) || !importer.IsAligned(target, size)) {
        SKIP("The driver imports larger blocks than the pages of this test");
    }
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
    CHECK(from.view != nullptr);
    CHECK(chunk.view != nullptr);
    CHECK(chunk.host == target);

    const Vulkan::vk::CommandPool pool = MakeCommandPool(device);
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
        REQUIRE(Copy(device, pool, *from.buffer, *to, size));
        CHECK(std::equal(bytes.begin(), bytes.end(), target));
    }
}

TEST_CASE("NVN host import: NVIDIA's driver doesn't get memory that can't be protected",
          "[nvn][host_import]") {
    const DirectVulkan direct;
    const Vulkan::Device& device = *direct.vulkan->device;
    const Vulkan::Nvn::HostImporter importer{device, device.GetAllocator()};
    if (!importer.Available()) {
        SKIP("No VK_EXT_external_memory_host");
    }
    // Without fastmem the fault handler doesn't track the memory.
    const Common::HostMemoryTestAccess allocations{false};
    Common::HostMemory memory{0x10000, 0x400000};
    u8* const base = memory.BackingBasePointer();
    REQUIRE(base != nullptr);
    REQUIRE(memory.CommitBacking(0, 0x10000));
    const u64 refused = Common::HostMemory::GetImportGuardStats().refused;
    std::string_view reason;
    CHECK(memory.GuardImport(base, 0x10000, &reason) == nullptr);
    CHECK(reason == memory.ImportGuardObstacle());
    CHECK(Common::HostMemory::GetImportGuardStats().refused == refused + 1);
    std::string error;
    Vulkan::Nvn::ImportedChunk chunk;
    chunk.pin_memory = &memory;
    const VkResult result =
        importer.ImportChunk(base, 0x10000, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, chunk, error);
    if (device.GetDriverID() == VK_DRIVER_ID_NVIDIA_PROPRIETARY) {
        CHECK(result == VK_ERROR_INVALID_EXTERNAL_HANDLE);
        CHECK(error == "the guest memory can't be protected during an import: there is no arena");
    } else {
        // No other driver is known to need it.
        CHECK(result == VK_SUCCESS);
    }
}

TEST_CASE("NVN host import: the guard protects every view and gives back what each had",
          "[nvn][host_import]") {
    GuardedMemory guest;
    Common::HostMemory& memory = guest.memory;
    // Of the pages in the first mapping: 2 can't be read, 5 can't be written, and so the last.
    memory.Protect(GuardedMemory::First + 2 * PageSize, PageSize, Common::MemoryPermission{});
    memory.Protect(GuardedMemory::First + 5 * PageSize, PageSize, Common::MemoryPermission::Read);
    memory.Protect(GuardedMemory::First + 7 * PageSize, PageSize, Common::MemoryPermission::Read);
    const auto protections = [&](const u8* view) {
        std::vector<DWORD> result;
        for (size_t page = 0; page < 10; ++page) {
            result.push_back(Query(view - PageSize + page * PageSize).Protect);
        }
        return result;
    };
    constexpr DWORD RW = PAGE_READWRITE;
    constexpr DWORD RO = PAGE_READONLY;
    constexpr DWORD NA = PAGE_NOACCESS;
    const std::vector<DWORD> first{RW, RW, RW, NA, RW, RW, RO, RW, RO, RW};
    const std::vector<DWORD> open(10, RW);
    REQUIRE(protections(guest.first) == first);
    REQUIRE(memory.ImportGuardObstacle().empty());

    std::atomic<bool> asked{false};
    std::atomic<bool> done{false};
    std::jthread other;
    {
        const Common::ImportGuard guard = guest.Guard();
        REQUIRE(guard != nullptr);
        CHECK(protections(guest.first) ==
              std::vector<DWORD>{RW, RO, RO, NA, RO, RO, RO, RO, RO, RW});
        CHECK(protections(guest.backing) ==
              std::vector<DWORD>{RW, RO, RO, RO, RO, RO, RO, RO, RO, RW});
        for (size_t page = 0; page < 8; ++page) {
            CHECK(Query(guest.second + page * PageSize).Protect == RO);
        }
        CHECK(Query(guest.second + 8 * PageSize).Protect == RW);
        // The driver's own view stays as it is.
        const Common::ImportView view = memory.MapImportView(guest.backing, GuardedMemory::Size);
        REQUIRE(view != nullptr);
        CHECK(Query(view.get()).Protect == RW);
        // A change asked for meanwhile comes after.
        other = std::jthread{[&] {
            asked = true;
            memory.Protect(GuardedMemory::First, PageSize, Common::MemoryPermission::Read);
            done = true;
        }};
        REQUIRE(Eventually([&] { return asked.load(); }));
        std::this_thread::sleep_for(50ms);
        CHECK_FALSE(done);
    }
    other.join();
    CHECK(protections(guest.first) == std::vector<DWORD>{RW, RO, RW, NA, RW, RW, RO, RW, RO, RW});
    CHECK(protections(guest.backing) == open);
    CHECK(Query(guest.second).RegionSize == 0x20000);
}

TEST_CASE("NVN host import: writes wait for the guard and none is lost", "[nvn][host_import]") {
    GuardedMemory guest;
    const u64 waits = Common::HostMemory::GetImportGuardStats().waits;
    std::array<std::atomic<bool>, 3> started{};
    std::array<std::atomic<bool>, 3> done{};
    std::vector<std::jthread> writers;
    {
        const Common::ImportGuard guard = guest.Guard();
        REQUIRE(guard != nullptr);
        for (size_t i = 0; i < 3; ++i) {
            writers.emplace_back([&, i] {
                u8* const view = std::array{guest.backing, guest.first, guest.second}[i];
                started[i] = true;
                *reinterpret_cast<volatile u32*>(view + i * PageSize) =
                    0x1234 + static_cast<u32>(i);
                done[i] = true;
            });
        }
        REQUIRE(Eventually([&] { return started[0] && started[1] && started[2]; }));
        std::this_thread::sleep_for(50ms);
        CHECK_FALSE((done[0] || done[1] || done[2]));
        // Reads don't, nor writes to other pages of the backing.
        CHECK(guest.first[0] == 0);
        guest.backing[GuardedMemory::Size] = 1;
    }
    writers.clear();
    for (size_t i = 0; i < 3; ++i) {
        CAPTURE(i);
        u32 value;
        std::memcpy(&value, guest.backing + i * PageSize, sizeof(value));
        CHECK(value == 0x1234 + i);
    }
    CHECK(Common::HostMemory::GetImportGuardStats().waits >= waits + 3);
}

TEST_CASE("NVN host import: a commit under way ends before the guard begins",
          "[nvn][host_import]") {
    constexpr size_t Granule = 0x10000;
    Common::HostMemory memory{16 * Granule, 0x400000};
    REQUIRE(memory.VirtualBasePointer() != nullptr);
    u8* const page = memory.BackingBasePointer() + 4 * Granule;
    if (Query(page).State != MEM_RESERVE) {
        SKIP("Needs a reserved section");
    }
    g_paused = false;
    g_resume = false;
    Common::HostMemoryTestAccess::SetFaultCommitPause(&PauseHandler);
    std::jthread writer{[&] { *reinterpret_cast<volatile u8*>(page) = 7; }};
    std::atomic<bool> guarded{false};
    DWORD protection{};
    std::jthread importer;
    SCOPE_EXIT {
        g_resume = true;
        Common::HostMemoryTestAccess::SetFaultCommitPause(nullptr);
    };
    // The handler found the page without memory and is about to commit it. Meanwhile the kernel
    // does, and an import comes.
    REQUIRE(Eventually([&] { return g_paused.load(); }));
    REQUIRE(memory.CommitBacking(4 * Granule, Granule));
    importer = std::jthread{[&] {
        const Common::ImportGuard guard = memory.GuardImport(page, Granule);
        guarded = guard != nullptr;
        std::this_thread::sleep_for(20ms);
        MEMORY_BASIC_INFORMATION info{};
        VirtualQuery(page, &info, sizeof(info));
        protection = info.Protect;
    }};
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(guarded);
    g_resume = true;
    importer.join();
    writer.join();
    CHECK(guarded);
    CHECK(protection == PAGE_READONLY);
    CHECK(page[0] == 7);
    CHECK(Query(page).Protect == PAGE_READWRITE);

    // A new one waits for the guard, which it could undo.
    std::atomic<bool> committed{false};
    std::jthread kernel;
    {
        const Common::ImportGuard guard = memory.GuardImport(page, Granule);
        REQUIRE(guard != nullptr);
        kernel = std::jthread{[&] { committed = memory.CommitBacking(6 * Granule, Granule); }};
        std::this_thread::sleep_for(50ms);
        CHECK_FALSE(committed);
    }
    kernel.join();
    CHECK(committed);
}

TEST_CASE("NVN host import: a write that failed before the guard ended is tried again",
          "[nvn][host_import]") {
    GuardedMemory guest;
    // Out of the working set, the handler can't tell whether the page can be written by then.
    const bool resident = GENERATE(true, false);
    const size_t view = GENERATE(0, 1, 2);
    CAPTURE(resident, view);
    volatile u32* const word = reinterpret_cast<volatile u32*>(
        std::array{guest.backing, guest.first, guest.second}[view] + 3 * PageSize);
    *word = 1;
    const u64 waits = Common::HostMemory::GetImportGuardStats().waits;
    EarlyHandler early;
    std::jthread writer;
    SCOPE_EXIT {
        g_resume = true;
    };
    {
        const Common::ImportGuard guard = guest.Guard();
        REQUIRE(guard != nullptr);
        writer = std::jthread{[&] {
            EarlyHandler::thread = GetCurrentThreadId();
            *word = 2;
        }};
        REQUIRE(Eventually([] { return g_paused.load(); }));
    }
    if (!resident) {
        REQUIRE(SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                                         static_cast<SIZE_T>(-1)));
    }
    g_resume = true;
    writer.join();
    CHECK(*word == 2);
    // The handler didn't find the guard any more.
    CHECK(Common::HostMemory::GetImportGuardStats().waits == waits);
}

TEST_CASE("NVN host import: a write waits for a guard that begins while its page is looked at",
          "[nvn][host_import]") {
    GuardedMemory guest;
    const bool resident = GENERATE(true, false);
    CAPTURE(resident);
    constexpr size_t Page = GuardedMemory::First + 3 * PageSize;
    volatile u32* const word =
        reinterpret_cast<volatile u32*>(guest.memory.VirtualBasePointer() + Page);
    *word = 1;
    // Before the first guard, no failed write is looked at.
    REQUIRE(guest.Guard() != nullptr);
    guest.memory.Protect(Page, PageSize, Common::MemoryPermission::Read);
    const u64 waits = Common::HostMemory::GetImportGuardStats().waits;
    g_paused = false;
    g_resume = false;
    g_pause_next = true;
    LateHandler late;
    std::atomic<bool> done{false};
    std::jthread writer;
    Common::ImportGuard guard;
    SCOPE_EXIT {
        guard.reset();
        g_resume = true;
        LateHandler::released = true;
        Common::HostMemoryTestAccess::SetArenaWritePause(nullptr);
        guest.memory.Protect(Page, PageSize, Common::MemoryPermission::ReadWrite);
    };
    Common::HostMemoryTestAccess::SetArenaWritePause(&PauseFirst);
    writer = std::jthread{[&] {
        LateHandler::thread = GetCurrentThreadId();
        *word = 2;
        done = true;
    }};
    // The handler found no guard. The page can be written again by the time it looks at it, but for
    // the guard that comes in between.
    REQUIRE(Eventually([] { return g_paused.load(); }));
    guest.memory.Protect(Page, PageSize, Common::MemoryPermission::ReadWrite);
    guard = guest.Guard();
    REQUIRE(guard != nullptr);
    if (!resident) {
        REQUIRE(SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                                         static_cast<SIZE_T>(-1)));
    }
    const u64 checked = Common::HostMemory::GetImportGuardStats().checked_writes;
    g_resume = true;
    CHECK(Eventually(
        [&] { return Common::HostMemory::GetImportGuardStats().checked_writes > checked; }));
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(done);
    CHECK(LateHandler::writes == 0);
    guard.reset();
    LateHandler::released = true;
    writer.join();
    CHECK(*word == 2);
    CHECK(LateHandler::writes == 0);
    CHECK(Common::HostMemory::GetImportGuardStats().waits == waits + 1);
}

TEST_CASE("NVN host import: a write that can't succeed isn't kept back by one guard after another",
          "[nvn][host_import]") {
    GuardedMemory guest;
    constexpr size_t Page = GuardedMemory::First + 3 * PageSize;
    volatile u32* const word =
        reinterpret_cast<volatile u32*>(guest.memory.VirtualBasePointer() + Page);
    *word = 1;
    guest.memory.Protect(Page, PageSize, Common::MemoryPermission::Read);
    LateHandler late;
    std::atomic<bool> stop{false};
    std::atomic<int> guards{0};
    std::jthread writer;
    std::jthread importer;
    SCOPE_EXIT {
        stop = true;
        guest.memory.Protect(Page, PageSize, Common::MemoryPermission::ReadWrite);
        LateHandler::released = true;
    };
    importer = std::jthread{[&] {
        while (!stop) {
            {
                const Common::ImportGuard guard = guest.Guard();
                std::this_thread::sleep_for(1ms);
            }
            ++guards;
            std::this_thread::sleep_for(1ms);
        }
    }};
    REQUIRE(Eventually([&] { return guards > 2; }));
    writer = std::jthread{[&] {
        LateHandler::thread = GetCurrentThreadId();
        *word = 2;
    }};
    CHECK(Eventually([] { return LateHandler::writes > 0; }));
    CHECK(*word == 1);
}

TEST_CASE("NVN host import: the guard takes pages protected one by one", "[nvn][host_import]") {
    constexpr size_t Size = 0x1000000;
    constexpr size_t Pages = Size / PageSize;
    Common::HostMemory memory{Size, 0x2000000};
    u8* const arena = memory.VirtualBasePointer();
    REQUIRE(arena != nullptr);
    memory.Map(0, 0, Size, Common::MemoryPermission::ReadWrite, false);
    for (size_t page = 1; page < Pages; page += 2) {
        memory.Protect(page * PageSize, PageSize, Common::MemoryPermission::Read);
    }
    const auto wrong = [&](DWORD even) {
        size_t count = 0;
        for (size_t page = 0; page < Pages; ++page) {
            count += Query(arena + page * PageSize).Protect !=
                     (page % 2 == 0 ? even : static_cast<DWORD>(PAGE_READONLY));
        }
        return count;
    };
    REQUIRE(wrong(PAGE_READWRITE) == 0);
    {
        std::string_view reason;
        const Common::ImportGuard guard =
            memory.GuardImport(memory.BackingBasePointer(), Size, &reason);
        CAPTURE(reason);
        REQUIRE(guard != nullptr);
        CHECK(Query(arena).RegionSize == Size);
        CHECK(Query(arena).Protect == PAGE_READONLY);
    }
    CHECK(wrong(PAGE_READWRITE) == 0);
}

TEST_CASE("NVN host import: a second commit of the same memory ends before the guard begins",
          "[nvn][host_import]") {
    constexpr size_t Granule = 0x10000;
    Common::HostMemory memory{16 * Granule, 0x400000};
    REQUIRE(memory.VirtualBasePointer() != nullptr);
    u8* const page = memory.BackingBasePointer() + 4 * Granule;
    if (Query(page).State != MEM_RESERVE) {
        SKIP("Needs a reserved section");
    }
    g_paused = false;
    g_resume = false;
    g_pause_next = true;
    std::atomic<bool> guarded{false};
    DWORD protection{};
    std::jthread first;
    std::jthread importer;
    SCOPE_EXIT {
        g_resume = true;
        Common::HostMemoryTestAccess::SetCommitPause(nullptr);
    };
    Common::HostMemoryTestAccess::SetCommitPause(&PauseFirst);
    // It found the granule without memory. Before it commits it, another thread does.
    first = std::jthread{[&] { static_cast<void>(memory.CommitBacking(4 * Granule, Granule)); }};
    REQUIRE(Eventually([] { return g_paused.load(); }));
    REQUIRE(memory.CommitBacking(4 * Granule, Granule));
    REQUIRE(memory.UncommittedBytes(4 * Granule, Granule) == 0);
    importer = std::jthread{[&] {
        const Common::ImportGuard guard = memory.GuardImport(page, Granule);
        guarded = guard != nullptr;
        std::this_thread::sleep_for(50ms);
        MEMORY_BASIC_INFORMATION info{};
        VirtualQuery(page, &info, sizeof(info));
        protection = info.Protect;
    }};
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(guarded);
    g_resume = true;
    first.join();
    importer.join();
    CHECK(guarded);
    CHECK(protection == PAGE_READONLY);

    // Memory that is all there already needs no lock.
    std::atomic<bool> done{false};
    std::jthread again;
    // If it does need it, it gets it at the end.
    const Common::ImportGuard guard = memory.GuardImport(page, Granule);
    REQUIRE(guard != nullptr);
    again = std::jthread{[&] { done = memory.CommitBacking(4 * Granule, Granule); }};
    CHECK(Eventually([&] { return done.load(); }));
}

TEST_CASE("NVN host import: compiled stores that wait stay compiled", "[nvn][host_import]") {
    struct Env final : JitTest::BlockEnv {
        void MemoryWrite(u64, u64, size_t) override {
            ++slow_writes;
        }
        bool MemoryWriteExclusive64(u64, u64, u64) override {
            ++slow_writes;
            return true;
        }
        std::atomic<int> slow_writes{};
    };
    GuardedMemory guest;
    Env env;
    env.code = {
        0xF9000001, // STR X1, [X0]
        0xC85F7C44, // LDXR X4, [X2]
        0xC8037C41, // STXR W3, X1, [X2]
        JitTest::Svc0,
    };
    Dynarmic::ExclusiveMonitor monitor{1};
    JitTest::A64::UserConfig config{};
    config.callbacks = &env;
    config.global_monitor = &monitor;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(guest.memory.VirtualBasePointer());
    config.fastmem_address_space_bits = 64;
    config.fastmem_exclusive_access = true;
    config.recompile_on_fastmem_failure = true;
    config.recompile_on_exclusive_fastmem_failure = true;
    JitTest::A64::Jit jit{config};
    env.jit = &jit;
    const auto run = [&](u64 value) {
        jit.SetPC(0);
        jit.SetRegister(0, GuardedMemory::First + 8);
        jit.SetRegister(1, value);
        jit.SetRegister(2, GuardedMemory::Second + 3 * PageSize);
        jit.Run();
    };
    const auto stored = [&](size_t offset) {
        u64 value;
        std::memcpy(&value, guest.backing + offset, sizeof(value));
        return value;
    };
    run(11);
    REQUIRE(env.slow_writes == 0);
    REQUIRE(stored(8) == 11);
    REQUIRE(stored(3 * PageSize) == 11);

    std::atomic<bool> done{false};
    std::jthread core;
    {
        const Common::ImportGuard guard = guest.Guard();
        REQUIRE(guard != nullptr);
        core = std::jthread{[&] {
            run(22);
            done = true;
        }};
        std::this_thread::sleep_for(50ms);
        CHECK_FALSE(done);
        CHECK(stored(8) == 11);
    }
    core.join();
    CHECK(env.slow_writes == 0);
    CHECK(jit.GetRegister(3) == 0);
    CHECK(stored(8) == 22);
    CHECK(stored(3 * PageSize) == 22);

    // A page that the guest may not write still gets to the JIT's own handler.
    guest.memory.Protect(GuardedMemory::First, PageSize, Common::MemoryPermission::Read);
    run(33);
    CHECK(env.slow_writes == 1);
    CHECK(stored(8) == 22);
    CHECK(stored(3 * PageSize) == 33);
}

TEST_CASE("NVN host import: writes during an import survive it", "[nvn][host_import]") {
    const DirectVulkan direct;
    const Vulkan::Device& device = *direct.vulkan->device;
    const Vulkan::Nvn::HostImporter importer{device, device.GetAllocator()};
    if (!importer.Available()) {
        SKIP("No VK_EXT_external_memory_host");
    }
    constexpr size_t Size = 0x200000;
    constexpr size_t Pages = Size / PageSize;
    constexpr size_t Writers = 4;
    Common::HostMemory memory{Size, 0x1000000};
    u8* const arena = memory.VirtualBasePointer();
    REQUIRE(arena != nullptr);
    memory.Map(0, 0, Size, Common::MemoryPermission::ReadWrite, false);
    memory.Map(0x800000, 0, Size, Common::MemoryPermission::ReadWrite, false);
    const std::array<u8*, 3> views{memory.BackingBasePointer(), arena, arena + 0x800000};

    enum class Call { GuardedImport, UnguardedImport, Properties };
    const Call call = GENERATE(Call::GuardedImport, Call::UnguardedImport, Call::Properties);
    CAPTURE(static_cast<int>(call));
    Common::HostMemoryTestAccess::SetImportGuardOff(call == Call::UnguardedImport);
    SCOPE_EXIT {
        Common::HostMemoryTestAccess::SetImportGuardOff(false);
    };
    // Each thread has its own pages, and finds in them what it wrote last through another view.
    std::atomic<bool> stop{false};
    std::atomic<u64> lost{};
    std::vector<std::jthread> writers;
    SCOPE_EXIT {
        stop = true;
    };
    for (size_t writer = 0; writer < Writers; ++writer) {
        writers.emplace_back([&, writer] {
            for (u32 pass = 0; !stop; ++pass) {
                for (size_t page = writer; page < Pages; page += Writers) {
                    const auto word = [&](u32 view) {
                        return reinterpret_cast<volatile u32*>(views[view % 3] + page * PageSize);
                    };
                    if (pass != 0 && *word(pass) != pass) {
                        ++lost;
                    }
                    *word(pass + 1) = pass + 1;
                }
            }
        });
    }
    const auto get_properties = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
        device.GetDispatchLoader().vkGetDeviceProcAddr(*device.GetLogical(),
                                                       "vkGetMemoryHostPointerPropertiesEXT"));
    const Vulkan::vk::CommandPool pool = MakeCommandPool(device);
    Common::HostMemory other{Size, 0x400000};
    REQUIRE(other.CommitBacking(0, Size));
    Vulkan::Nvn::ImportedBuffer target;
    std::string target_error;
    REQUIRE(importer.Import(other.BackingBasePointer(), Size, &other,
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT, target, target_error) == VK_SUCCESS);
    int failed = 0;
    int imports = 0;
    const auto end = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < end) {
        if (call == Call::Properties) {
            // It's asked for outside the guard.
            const Common::ImportView view = memory.MapImportView(views[0], Size);
            VkMemoryHostPointerPropertiesEXT properties{
                .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
                .pNext = nullptr,
                .memoryTypeBits = 0,
            };
            failed += get_properties(*device.GetLogical(),
                                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                     view.get(), &properties) != VK_SUCCESS;
            ++imports;
            continue;
        }
        Vulkan::Nvn::ImportedChunk chunk;
        chunk.pin_memory = &memory;
        std::string error;
        failed += importer.ImportChunk(views[0], Size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, chunk,
                                       error) != VK_SUCCESS;
        ++imports;
        if (call == Call::GuardedImport && chunk.host != nullptr) {
            // The guard has gone by the bind and the first use.
            Vulkan::vk::Buffer buffer;
            failed += importer.CreateBufferInChunk(chunk, 0, Size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                   buffer, error) != VK_SUCCESS ||
                      !Copy(device, pool, *buffer, *target.buffer, Size);
        }
    }
    stop = true;
    writers.clear();
    CAPTURE(imports);
    CHECK(failed == 0);
    if (call != Call::UnguardedImport) {
        CHECK(lost == 0);
    } else if (lost == 0) {
        WARN("Without the guard " << device.GetDriverName() << " lost no writes either, in "
                                  << imports << " imports");
    } else {
        WARN("Without the guard " << device.GetDriverName() << " lost " << lost << " writes in "
                                  << imports << " imports");
    }
}

#endif
