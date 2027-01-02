// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "common/alignment.h"
#include "common/host_memory.h"
#include "common/memory_detect.h"
#include "common/memory_numbers.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/program_metadata.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_page_buffer.h"
#include "core/hle/kernel/k_page_group.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_shared_memory.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc_results.h"
#include "tests/common/host_memory_test_access.h"
#include "tests/core/kernel_start_commits.h"
#include "tests/core/system_test_context.h"

namespace {
constexpr size_t Backing = 0x100000;
constexpr size_t Virtual = 0x400000;

#ifdef _WIN32
constexpr auto ReadWrite = Common::MemoryPermission::ReadWrite;

MEMORY_BASIC_INFORMATION Query(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(address, &info, sizeof(info)) == sizeof(info));
    return info;
}
#endif
} // namespace

TEST_CASE("CommitBacking refuses ranges that end past guest memory", "[host_memory_commit]") {
    Common::HostMemory memory{Backing, Virtual};
    REQUIRE(memory.BackingBasePointer() != nullptr);
    CHECK(memory.CommitBacking(0, 0));
    CHECK(memory.CommitBacking(0, Backing));
    const u64 committed = memory.CommittedBytes();
    CHECK_FALSE(memory.CommitBacking(Backing, 0x1000));
    CHECK_FALSE(memory.CommitBacking(Backing - 0x1000, 0x2000));
    CHECK_FALSE(memory.CommitBacking(0x1000, ~size_t{0}));
    CHECK_FALSE(memory.CommitBacking(~size_t{0} - 0xfff, 0x1000));
    CHECK(memory.CommittedBytes() == committed);
#ifdef _WIN32
    if (memory.VirtualBasePointer() != nullptr) {
        CHECK(committed == Backing);
    }
#endif
}

TEST_CASE("CommitBacking checks requests against the exact guest memory size",
          "[host_memory_commit]") {
    // The section's last page is only partly guest memory.
    constexpr size_t Unaligned = Backing + 0x1001;
    Common::HostMemory memory{Unaligned, Virtual};
    REQUIRE(memory.BackingBasePointer() != nullptr);
    CHECK(memory.CommitBacking(Unaligned - 1, 1));
    CHECK(memory.CommitBacking(Backing, 0x1001));
    CHECK_FALSE(memory.CommitBacking(Unaligned, 1));
    CHECK_FALSE(memory.CommitBacking(Backing + 0x1800, 1));
    CHECK_FALSE(memory.CommitBacking(Backing, 0x1002));
    CHECK(memory.CommitBacking(Unaligned, 0));
}

#ifdef _WIN32
TEST_CASE("Windows guest memory is committed as it is handed out or first used",
          "[host_memory_commit]") {
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena, or the section is committed whole");
    }
    CHECK(Query(backing).State == MEM_RESERVE);

    REQUIRE(memory.MarkUsed(0x10000, 0x1000));
    CHECK(Query(backing + 0x10000).State == MEM_COMMIT);
    CHECK(Query(backing + 0x1f000).State == MEM_COMMIT); // the whole 64 KiB
    CHECK(Query(backing + 0x20000).State == MEM_RESERVE);

    memory.Map(0x40000, 0x30000, 0x2000, ReadWrite, false);
    CHECK(Query(backing + 0x30000).State == MEM_RESERVE);
    u8* const view = memory.VirtualBasePointer() + 0x40000;
    view[0] = 0x5a;
    CHECK(Query(backing + 0x30000).State == MEM_COMMIT);
    CHECK(backing[0x30000] == 0x5a);
    memory.Protect(0x40000, 0x1000, Common::MemoryPermission::Read);
    CHECK(Query(view).Protect == PAGE_READONLY);

    // Out of commit, memory handed out is refused. Mapping it needs no commit.
    Common::HostMemoryTestAccess::FailCommits(memory, true);
    CHECK_FALSE(memory.MarkUsed(0x60000, 0x1000));
    memory.Map(0x80000, 0x70000, 0x1000, ReadWrite, false);
    CHECK(Query(backing + 0x70000).State == MEM_RESERVE);
    CHECK(Query(memory.VirtualBasePointer() + 0x80000).Type == MEM_MAPPED);
    Common::HostMemoryTestAccess::FailCommits(memory, false);
    CHECK(Query(backing + 0x60000).State == MEM_RESERVE);
}

TEST_CASE("Windows guest memory the fault handler can't track is committed whole",
          "[host_memory_commit]") {
    // The fault handler tracks 16 sections: past them a reserved one would fault with no handler.
    constexpr size_t Count = 17;
    std::vector<std::unique_ptr<Common::HostMemory>> memories;
    for (size_t i = 0; i < Count; ++i) {
        memories.push_back(std::make_unique<Common::HostMemory>(Backing, Virtual));
        REQUIRE(memories.back()->BackingBasePointer() != nullptr);
        if (memories.back()->VirtualBasePointer() == nullptr) {
            SKIP("no fastmem arena");
        }
    }
    size_t committed_whole = 0;
    for (const auto& memory : memories) {
        u8* const backing = memory->BackingBasePointer();
        if (Query(backing).State != MEM_COMMIT) {
            continue;
        }
        ++committed_whole;
        CHECK(Query(backing + Backing - 1).State == MEM_COMMIT);
        // Nothing handed this page out: a host access must not need the handler.
        backing[Backing - 1] = 0x5a;
        CHECK(backing[Backing - 1] == 0x5a);
        CHECK(memory->CommittedBytes() == 0);
    }
    CHECK(committed_whole >= 1);
    CHECK(Query(memories.front()->BackingBasePointer()).State == MEM_RESERVE);

    // Their slots come back once they are gone.
    memories.clear();
    Common::HostMemory memory{Backing, Virtual};
    REQUIRE(memory.BackingBasePointer() != nullptr);
    CHECK(Query(memory.BackingBasePointer()).State == MEM_RESERVE);
}

TEST_CASE("Windows guest memory is committed whole when the fault handler can't be installed",
          "[host_memory_commit]") {
    {
        Common::HostMemoryTestAccess access{false};
        access.AllowFastmem();
        access.FailFaultHandler();
        const size_t backing_size = access.BackingSize();
        // Every section, not only the first, while the registration keeps failing.
        std::vector<std::unique_ptr<Common::HostMemory>> memories;
        for (size_t i = 0; i < 2; ++i) {
            memories.push_back(std::make_unique<Common::HostMemory>(Backing, Virtual));
            REQUIRE(memories.back()->BackingBasePointer() != nullptr);
            if (memories.back()->VirtualBasePointer() == nullptr) {
                SKIP("no fastmem arena");
            }
        }
        CHECK(access.FastmemAttempts() == 2);
        for (const auto& memory : memories) {
            u8* const backing = memory->BackingBasePointer();
            CHECK(Query(backing).State == MEM_COMMIT);
            CHECK(Query(backing + backing_size - 1).State == MEM_COMMIT);
            // Nothing handed this page out: with no handler, the access must not need one.
            backing[backing_size - 1] = 0x5a;
            CHECK(backing[backing_size - 1] == 0x5a);
            CHECK(memory->CommittedBytes() == 0);
        }
    }
    // Once the injected failure is gone, a new section reserves again, and a write to a page
    // nothing handed out is committed by the fault handler.
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    CHECK(Query(backing).State == MEM_RESERVE);
    backing[0] = 0x5a;
    CHECK(backing[0] == 0x5a);
    CHECK(Query(backing).State == MEM_COMMIT);
}

TEST_CASE("The fault handler commits a section's pages while other sections come and go",
          "[host_memory_commit]") {
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    // Another thread registers and removes sections the whole time, reusing the handler's slots.
    // A handler that read a slot's range from two registrations, or committed in a view that went,
    // shows here as a missed or wrong commit, or as an access violation.
    // A jthread: a REQUIRE that throws below stops and joins it on the way out, where a joinable
    // std::thread would end the whole tests binary (std::terminate).
    std::atomic<size_t> churned{0};
    std::jthread churn{[&churned](std::stop_token stop) {
        while (!stop.stop_requested()) {
            const Common::HostMemory other{Backing, Virtual};
            churned.fetch_add(1, std::memory_order_relaxed);
        }
    }};
    // On a busy machine the rounds below could otherwise end before the thread starts.
    while (churned.load(std::memory_order_relaxed) == 0) {
        std::this_thread::yield();
    }
    for (size_t round = 0; round < 64; ++round) {
        Common::HostMemory section{Backing, Virtual};
        u8* const base = section.BackingBasePointer();
        REQUIRE(base != nullptr);
        for (size_t offset = 0; offset < Backing; offset += 0x10000) {
            if (Query(base + offset).State != MEM_RESERVE) {
                continue; // committed whole: past the tracked slots
            }
            base[offset] = static_cast<u8>(round);
            CHECK(base[offset] == static_cast<u8>(round));
            CHECK(Query(base + offset).State == MEM_COMMIT);
        }
    }
    for (size_t offset = 0; offset < Backing; offset += 0x10000) {
        backing[offset] = 0x5a;
        CHECK(backing[offset] == 0x5a);
    }
    churn.request_stop();
    churn.join();
    CHECK(churned.load() > 0);
}

#ifdef _MSC_VER
namespace {
// The fault handler's pause in the test below: says it stopped, waits to be let go, and records
// when it was, still holding the view (before the handler commits and lets go of it).
std::atomic<bool> g_handler_paused{false};
std::atomic<bool> g_handler_released{false};
std::atomic<int> g_order{0};
std::atomic<int> g_handler_resumed{0};
std::atomic<bool> g_teardown_entered{false};
void PauseHandler() {
    g_handler_paused.store(true);
    while (!g_handler_released.load()) {
        std::this_thread::yield();
    }
    g_handler_resumed = ++g_order;
}
void TeardownEntered() {
    g_teardown_entered.store(true);
}

/// VirtualQuery without Catch2's REQUIRE: for the interval in which the handler is paused, where a
/// throw would unwind into the threads' joins before the pause is released. False if it failed.
bool QueryQuiet(const void* address, MEMORY_BASIC_INFORMATION& info) {
    return VirtualQuery(address, &info, sizeof(info)) == sizeof(info);
}

// Writes the byte; false if the access still faulted after the vectored handler. That happens
// when the handler declined it, or when the teardown unmapped the view between the handler's
// return and the retried instruction (an access to a section while it is destroyed, which the
// hold does not cover). Kept apart from C++ objects with destructors, which __try does not allow
// beside it. SEH needs MSVC or clang-cl: MinGW builds leave the test out.
// clang only catches an access violation raised in a function called from the __try: with the store
// in the __try itself it drops the __except, and the fault ends the tests binary.
__declspec(noinline) void StoreByte(volatile u8* address, u8 value) {
    *address = value;
}
bool WriteByte(volatile u8* address, u8 value) {
    __try {
        StoreByte(address, value);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
} // namespace

TEST_CASE("A write that still faults after the vectored handler is caught",
          "[host_memory_commit]") {
    void* const page = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE, PAGE_NOACCESS);
    REQUIRE(page != nullptr);
    SCOPE_EXIT {
        VirtualFree(page, 0, MEM_RELEASE);
    };
    CHECK_FALSE(WriteByte(static_cast<u8*>(page), 0x5a));
}

TEST_CASE("A section's teardown waits for a fault handler that accepted it",
          "[host_memory_commit]") {
    const u64 uncommitted = Common::HostMemory::UncommittedGuestBytes();
    auto memory = std::make_unique<Common::HostMemory>(Backing, Virtual);
    u8* const backing = memory->BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory->VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    REQUIRE(Query(backing + 0x10000).State == MEM_RESERVE);
    g_handler_paused = false;
    g_handler_released = false;
    g_order = 0;
    g_handler_resumed = 0;
    g_teardown_entered = false;
    Common::HostMemoryTestAccess::SetFaultCommitPause(&PauseHandler);
    Common::HostMemoryTestAccess::SetRemoveRangeEntered(&TeardownEntered);
    SCOPE_EXIT {
        g_handler_released = true;
        Common::HostMemoryTestAccess::SetFaultCommitPause(nullptr);
        Common::HostMemoryTestAccess::SetRemoveRangeEntered(nullptr);
    };
    std::atomic<bool> written{false};
    std::jthread writer{[&] {
        // Faults: the handler accepts it and pauses before committing.
        written = WriteByte(backing + 0x10000, 0x5a);
    }};
    // Declared after the threads, so it runs before their joins: whatever leaves this scope, the
    // handler is let go first and the joins can't wait on it.
    SCOPE_EXIT {
        g_handler_released = true;
    };
    // A handler that declines the fault (or isn't the one that sees it) never pauses: the write
    // then fails in WriteByte and the writer ends. Give up after a deadline instead of waiting.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!g_handler_paused.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    if (!g_handler_paused.load()) {
        g_handler_released = true;
        writer.join();
        FAIL("the fault handler never accepted the write (written: " << written.load() << ")");
    }
    // The handler holds the view, before its commit. A teardown now must not unmap it.
    std::atomic<int> teardown_done{0};
    std::jthread teardown{[&] {
        memory.reset();
        teardown_done = ++g_order;
    }};
    SCOPE_EXIT {
        g_handler_released = true; // before the teardown's join, as for the writer's
    };
    // Nothing in the interval until the handler is let go may throw (see QueryQuiet): the results
    // are recorded and checked after.
    const auto entered_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!g_teardown_entered.load() && std::chrono::steady_clock::now() < entered_deadline) {
        std::this_thread::yield();
    }
    const bool entered = g_teardown_entered.load();
    // The teardown is inside RemoveRange, waiting for the handler. Give it time to go on wrongly.
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    const int done_while_held = teardown_done.load();
    MEMORY_BASIC_INFORMATION view{};
    MEMORY_BASIC_INFORMATION page{};
    const bool queried = QueryQuiet(backing, view) && QueryQuiet(backing + 0x10000, page);
    // Let the handler go: it commits in the view that is still mapped, and only once it has let
    // go does the teardown remove the registration and unmap.
    g_handler_released = true;
    writer.join();
    teardown.join();
    CHECK(entered);
    CHECK(done_while_held == 0);
    REQUIRE(queried);
    CHECK(view.Type == MEM_MAPPED);
    CHECK(page.State == MEM_RESERVE);
    CHECK(g_handler_resumed.load() == 1);
    CHECK(teardown_done.load() == 2);
    // What the handler committed meanwhile is counted once.
    CHECK(Common::HostMemory::UncommittedGuestBytes() == uncommitted);
    // Once the handler let go, the teardown may unmap before the retried store runs: the order
    // above is what the hold guarantees, the store's fate is not.
    if (!written.load()) {
        WARN("the retried write ran after the teardown unmapped the view");
    }
}
#endif
#endif

TEST_CASE("Kernel allocations fail softly when guest memory can't be committed",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();

    using Manager = Kernel::KMemoryManager;
    auto& manager = kernel.MemoryManager();
    const u32 option = Manager::EncodeOption(Manager::Pool::Application,
                                             Manager::Direction::FromFront);
    const size_t free_before = manager.GetFreeSize(Manager::Pool::Application);
    auto& buffer = system.DeviceMemory().buffer;
    constexpr size_t Pages = 32;

    Common::HostMemoryTestAccess::FailCommits(buffer, true);
    CHECK(manager.AllocateAndOpenContinuous(Pages, 1, option) == 0);
    {
        Kernel::KPageGroup group{kernel,
                                 kernel.GetSystemSystemResource().GetBlockInfoManagerPointer()};
        CHECK(manager.AllocateAndOpen(&group, Pages, option) == Kernel::ResultOutOfMemory);
        CHECK(group.GetNumPages() == 0);
    }
    // Nothing leaked: every page went back to the pool.
    CHECK(manager.GetFreeSize(Manager::Pool::Application) == free_before);

    // A failure after the first blocks frees those too.
    for (size_t succeeded = 1; succeeded <= 3; ++succeeded) {
        Kernel::KPageGroup group{kernel,
                                 kernel.GetSystemSystemResource().GetBlockInfoManagerPointer()};
        Common::HostMemoryTestAccess::FailCommitsAfter(buffer, succeeded);
        CHECK(manager.AllocateAndOpen(&group, Pages * 4 + 1, option) ==
              Kernel::ResultOutOfMemory);
        CHECK(group.GetNumPages() == 0);
        CHECK(manager.GetFreeSize(Manager::Pool::Application) == free_before);
    }

    Common::HostMemoryTestAccess::FailCommits(buffer, false);
    const Kernel::KPhysicalAddress block = manager.AllocateAndOpenContinuous(Pages, 1, option);
    CHECK(block != 0);
    {
        Kernel::KPageGroup group{kernel,
                                 kernel.GetSystemSystemResource().GetBlockInfoManagerPointer()};
        REQUIRE(manager.AllocateAndOpen(&group, Pages, option).IsSuccess());
        CHECK(group.GetNumPages() == Pages);
        group.Close(kernel);
    }
    if (block != 0) {
        manager.Close(block, Pages);
    }
    CHECK(manager.GetFreeSize(Manager::Pool::Application) == free_before);

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

TEST_CASE("An allocation that doesn't fit in the host's commit takes none of it",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();

    using Manager = Kernel::KMemoryManager;
    using Access = Common::HostMemoryTestAccess;
    auto& manager = kernel.MemoryManager();
    auto& buffer = system.DeviceMemory().buffer;
    const u32 option = Manager::EncodeOption(Manager::Pool::Application,
                                             Manager::Direction::FromFront);
    const size_t free_before = manager.GetFreeSize(Manager::Pool::Application);
    const u64 committed_before = buffer.CommittedBytes();
    const u64 refused_before = Common::HostMemory::RefusedCommits();
    constexpr size_t Pages = 0x1000;

    const auto allocate = [&] {
        Kernel::KPageGroup group{kernel,
                                 kernel.GetSystemSystemResource().GetBlockInfoManagerPointer()};
        const Result result = manager.AllocateAndOpen(&group, Pages, option);
        if (result.IsSuccess()) {
            group.Close(kernel);
        }
        return result;
    };
    // Only a reserved section (Windows) has anything left to commit, so only there is it refused.
    if (committed_before != 0) {
        constexpr size_t Unlimited = size_t{1} << 40;
        Access::SetCommitRoom(buffer, Pages * 0x1000 / 2);
        Access::FailCommitsAfter(buffer, Unlimited);
        CHECK(allocate() == Kernel::ResultOutOfMemory);
        CHECK(manager.AllocateAndOpenContinuous(Pages, 1, option) == 0);
        CHECK(Access::CommitsLeft(buffer) == Unlimited);
        CHECK(buffer.CommittedBytes() == committed_before);
        CHECK(Common::HostMemory::RefusedCommits() == refused_before + 2);
        CHECK(manager.GetFreeSize(Manager::Pool::Application) == free_before);
        Access::FailCommits(buffer, false);
    } else {
        Access::SetCommitRoom(buffer, 0);
        CHECK(allocate().IsSuccess());
        CHECK(Common::HostMemory::RefusedCommits() == refused_before);
    }
    Access::SetCommitRoom(buffer, Access::UnlimitedCommitRoom);
    CHECK(allocate().IsSuccess());
    CHECK(manager.GetFreeSize(Manager::Pool::Application) == free_before);

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

TEST_CASE("The kernel hands out a large block without committing it",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();

    using Manager = Kernel::KMemoryManager;
    auto& manager = kernel.MemoryManager();
    auto& buffer = system.DeviceMemory().buffer;
    const u32 option = Manager::EncodeOption(Manager::Pool::Application,
                                             Manager::Direction::FromFront);
    const size_t free_before = manager.GetFreeSize(Manager::Pool::Application);
    const u64 committed_before = buffer.CommittedBytes();
    {
        Kernel::KPageGroup group{kernel,
                                 kernel.GetSystemSystemResource().GetBlockInfoManagerPointer()};
        REQUIRE(manager.AllocateAndOpen(&group, 0x10000, option).IsSuccess()); // 256 MiB
        for (const auto& block : group) {
            buffer.ClearBackingRegion(GetInteger(block.GetAddress()) - Core::DramMemoryMap::Base,
                                      block.GetSize(), 0);
        }
        CHECK(buffer.CommittedBytes() == committed_before);
        u8* const first = system.DeviceMemory().GetPointer<u8>(group.begin()->GetAddress());
        *first = 0x5a;
        CHECK(buffer.CommittedBytes() == (committed_before != 0 ? committed_before + 0x10000 : 0));
        group.Close(kernel);
    }
    CHECK(manager.GetFreeSize(Manager::Pool::Application) == free_before);

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

TEST_CASE("A game's code is committed before the loader writes it",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();

    auto& buffer = system.DeviceMemory().buffer;
    constexpr size_t CodeSize = size_t{64} << 20;
    Kernel::KProcess* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process != nullptr);
    [[maybe_unused]] const u64 before = buffer.CommittedBytes();
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), CodeSize, 0, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
#ifdef _WIN32
    if (before != 0) {
        CHECK(buffer.CommittedBytes() >= before + CodeSize);
    }
#endif
    process->Close(kernel);

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

TEST_CASE("What Lichii uses has the game's memory once", "[host_memory_commit]") {
    constexpr size_t Size = size_t{256} << 20;
#ifdef __APPLE__
    {
        const Common::HostMemory memory{Size, Size * 2};
        if (!Common::MemoryNumbers::Now().pc_lichii) {
            SKIP("macOS doesn't tell what it counts twice");
        }
    }
#endif
    const auto used = [] { return Common::MemoryNumbers::Now().pc_lichii.value_or(0); };
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    // The number is for the whole process, and on macOS memory of other tests can go back late:
    // graphics memory did up to a second later. So another try can be needed there.
#ifdef __APPLE__
    constexpr u32 Tries = 5;
#else
    constexpr u32 Tries = 1;
#endif
    std::string tries;
    bool right = false;
    for (u32 i = 0; i < Tries && !right; ++i) {
        const u64 before = used();
        REQUIRE(before != 0);
        u64 with{};
        {
            Common::HostMemory memory{Size, Size * 2};
            REQUIRE(memory.BackingBasePointer() != nullptr);
            REQUIRE(memory.CommitBacking(0, Size));
            std::memset(memory.BackingBasePointer(), 1, Size);
            if (memory.VirtualBasePointer() != nullptr) {
                memory.Map(0, 0, Size, Common::MemoryPermission::ReadWrite, false);
                for (size_t at = 0; at < Size; at += 0x1000) {
                    REQUIRE(memory.VirtualBasePointer()[at] == 1);
                }
            }
            with = used();
        }
        const u64 after = used();
        right = with >= before + Size * 7 / 8 && with <= before + Size * 5 / 4 &&
                after <= before + Size / 4;
        tries += fmt::format("{} before, {} with {} of guest memory, {} after\n", before, with,
                             Size, after);
    }
    INFO(tries);
    CHECK(right);
#endif
}

#ifdef __APPLE__
TEST_CASE("Only guest memory used through both mappings is counted twice", "[host_memory_commit]") {
    namespace Numbers = Common::MemoryNumbers;
    using Clock = std::chrono::steady_clock;
    constexpr size_t Size = size_t{256} << 20;
    constexpr size_t Quarter = Size / 4;
    // Other tests can leave guest memory behind.
    const auto all = [] { return Common::HostMemory::ReadFootprint().value().twice; };
    const auto used = [] { return Numbers::Now().pc_lichii.value_or(0); };
    const auto refused = [] {
        Numbers::NoteRefused({});
        return Numbers::LastRefusal().value().pc_lichii.value_or(0);
    };
    const auto footprint = [] {
        task_vm_info_data_t info{};
        mach_msg_type_number_t size = TASK_VM_INFO_COUNT;
        REQUIRE(task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info),
                          &size) == KERN_SUCCESS);
        return u64{info.phys_footprint};
    };
    const auto near = [](u64 a, u64 b, u64 most) { return (a > b ? a - b : b - a) <= most; };
    // Whether a number is the footprint without this much. Memory of other tests can go back at any
    // time, for a second or so, so only a number between two equal footprints counts.
    const auto leaves_out = [&](const auto& number, u64 bytes) {
        constexpr u64 Close = u64{1} << 20;
        for (u32 i = 0; i < 50; ++i) {
            const u64 before = footprint();
            const u64 value = number();
            if (near(footprint(), before, Close)) {
                UNSCOPED_INFO(value << " of " << before << " without " << bytes);
                return near(value + bytes, before, Close * 2);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        UNSCOPED_INFO("the footprint never stays the same");
        return false;
    };
    SCOPE_EXIT {
        Numbers::ForgetRefused();
    };
    if (const Common::HostMemory probe{Size, Size}; !all()) {
        SKIP("macOS doesn't tell what it counts twice");
    }
    const u64 left_behind = all().value();
    const auto twice = [&] { return all().value() - left_behind; };
    // A VM can have guest memory that isn't shared memory, which has only one other mapping.
    Common::HostMemory::NoteMappedInVm(true);
    CHECK_FALSE(all());
    Common::HostMemory::NoteMappedInVm(false);
    const auto map = [](Common::HostMemory& memory) {
        // The second half of the memory comes first in the guest's addresses.
        memory.Map(Size, Size / 2, Size / 2, Common::MemoryPermission::ReadWrite, false);
        memory.Map(Size * 2, 0, Size / 2, Common::MemoryPermission::ReadWrite, false);
    };
    auto memory = std::make_unique<Common::HostMemory>(Size, Size * 4);
    u8* const backing = memory->BackingBasePointer();
    u8* const guest = memory->VirtualBasePointer();
    REQUIRE(guest != nullptr);
    CHECK(twice() == u64{0});
    map(*memory);
    std::memset(backing, 1, Quarter * 3);
    CHECK(twice() == u64{0});
    CHECK(leaves_out(used, left_behind));
    // Quarters 3 and 4 through the guest's mapping: only quarter 3 was used through both.
    std::memset(guest + Size, 2, Size / 2);
    CHECK(twice() == u64{Quarter});
    CHECK(leaves_out(used, left_behind + Quarter));

    SECTION("macOS counts a page for each mapping it was used through") {
        std::string tries;
        bool right = false;
        for (u32 i = 0; i < 5 && !right; ++i) {
            Common::HostMemory both{Size, Size};
            both.Map(0, 0, Quarter, Common::MemoryPermission::ReadWrite, false);
            const u64 none = footprint();
            std::memset(both.BackingBasePointer(), 1, Quarter);
            const u64 one = footprint();
            std::memset(both.VirtualBasePointer(), 1, Quarter);
            const u64 two = footprint();
            both.Protect(0, Quarter, Common::MemoryPermission{});
            const u64 hidden = footprint();
            right = near(one, none + Quarter, Quarter / 4) &&
                    near(two, one + Quarter, Quarter / 4) && near(hidden, one, Quarter / 4);
            tries += fmt::format("{} {} {} {}\n", none, one, two, hidden);
        }
        INFO(tries);
        CHECK(right);
    }
    SECTION("Pages that can't be accessed are not counted for that mapping") {
        memory->Protect(Size, Quarter / 2, Common::MemoryPermission{});
        CHECK(twice() == u64{Quarter / 2});
        memory->Protect(Size, Quarter, Common::MemoryPermission{});
        CHECK(twice() == u64{0});
        CHECK(leaves_out(used, left_behind));
        memory->Unmap(Size, Size / 2, false);
        CHECK(twice() == u64{0});
    }
    SECTION("A refused request reuses a count of the last second") {
        const auto start = Clock::now();
        CHECK(leaves_out(used, left_behind + Quarter));
        std::memset(guest + Size * 2, 3, Quarter);
        const bool old = leaves_out(refused, left_behind + Quarter);
        if (Clock::now() - start < std::chrono::milliseconds{900}) {
            CHECK(old);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1100});
        CHECK(leaves_out(refused, left_behind + Quarter * 2));
        // Anything else counts afresh.
        std::memset(guest + Size * 2 + Quarter, 3, Quarter);
        CHECK(leaves_out(used, left_behind + Quarter * 3));
    }
    SECTION("A count is not reused after guest memory is released") {
        CHECK(leaves_out(used, left_behind + Quarter));
        memory.reset();
        CHECK(leaves_out(refused, left_behind));
        memory = std::make_unique<Common::HostMemory>(Size, Size * 4);
        std::memset(memory->BackingBasePointer(), 1, Size);
        CHECK(leaves_out(refused, left_behind));
    }
    SECTION("All guest memories are counted") {
        CHECK(leaves_out(refused, left_behind + Quarter));
        auto other = std::make_unique<Common::HostMemory>(Size, Size * 4);
        map(*other);
        std::memset(other->BackingBasePointer(), 1, Quarter);
        std::memset(other->VirtualBasePointer() + Size * 2, 2, Quarter);
        // Also by a refused request: the count from before has nothing of the new one.
        CHECK(leaves_out(refused, left_behind + Quarter * 2));
        CHECK(twice() == u64{Quarter * 2});
        CHECK(leaves_out(used, left_behind + Quarter * 2));
        SECTION("The older one is left") {
            other.reset();
            CHECK(twice() == u64{Quarter});
            CHECK(leaves_out(used, left_behind + Quarter));
        }
        SECTION("The newer one is left") {
            memory.reset();
            CHECK(twice() == u64{Quarter});
            CHECK(leaves_out(used, left_behind + Quarter));
        }
    }
    SECTION("Guest memory above 4 GiB is compared with itself") {
        constexpr size_t GiB = size_t{1} << 30;
        constexpr size_t Offset = Quarter;
        // Nearly all of it is never used, so it takes no memory.
        Common::HostMemory large{GiB * 6, GiB};
        REQUIRE(large.VirtualBasePointer() != nullptr);
        large.Map(0, GiB * 4 + Offset, Quarter, Common::MemoryPermission::ReadWrite, false);
        large.VirtualBasePointer()[0] = 1;
        large.BackingBasePointer()[Offset] = 1;
        if (!all()) {
            const Numbers::Numbers now = Numbers::Now();
            CHECK_FALSE(now.pc_lichii);
            CHECK(now.pc_lichii_most);
            SKIP("macOS has this much shared memory in parts, so there is no number");
        }
        CHECK(twice() == u64{Quarter});
        large.BackingBasePointer()[GiB * 4 + Offset] = 1;
        CHECK(twice() == u64{Quarter} + static_cast<u64>(getpagesize()));
    }
    SECTION("The number isn't known when macOS has the shared memory in parts") {
        const auto page = static_cast<size_t>(getpagesize());
        auto other = std::make_unique<Common::HostMemory>(Size, Size);
        REQUIRE(all());
        // Something else in place of its last page
        REQUIRE(mmap(other->BackingBasePointer() + Size - page, page, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED);
        CHECK_FALSE(all());
        CHECK_FALSE(Numbers::Now().pc_lichii);
        CHECK(leaves_out([] { return Numbers::Now().pc_lichii_most.value_or(0); }, 0));
        Numbers::NoteRefused({});
        CHECK_FALSE(Numbers::LastRefusal().value().pc_lichii);
        other.reset();
        CHECK(leaves_out(refused, left_behind + Quarter));
    }
    SECTION("Guest memory can go away during a count") {
        std::atomic<bool> done{};
        std::atomic<u32> counts{};
        std::thread counter{[&] {
            while (!done) {
                const auto number = all();
                counts += number && *number >= left_behind + Quarter;
                // The lock takes no turns: without a pause this thread would keep it.
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }};
        u32 rounds = 0;
        for (; rounds < 50 || (counts < 5 && rounds < 5000); ++rounds) {
            Common::HostMemory other{Quarter / 4, Quarter};
            other.Map(0, 0, Quarter / 4, Common::MemoryPermission::ReadWrite, false);
            std::memset(other.BackingBasePointer(), 1, Quarter / 64);
            std::memset(other.VirtualBasePointer(), 1, Quarter / 64);
        }
        done = true;
        counter.join();
        CHECK(counts >= 5);
        CHECK(twice() == u64{Quarter});
    }
    SECTION("The number isn't known while a VM has guest memory") {
        Common::HostMemory::NoteMappedInVm(true);
        CHECK_FALSE(all());
        CHECK_FALSE(Numbers::Now().pc_lichii);
        CHECK(leaves_out([] { return Numbers::Now().pc_lichii_most.value_or(0); }, 0));
        // The next VM can be there before the last one is gone.
        Common::HostMemory::NoteMappedInVm(true);
        Common::HostMemory::NoteMappedInVm(false);
        CHECK_FALSE(all());
        Common::HostMemory::NoteMappedInVm(false);
        CHECK(twice() == u64{Quarter});
    }
}
#endif

TEST_CASE("Guest memory counts as still to be committed until it is committed or released",
          "[host_memory_commit]") {
    const u64 before = Common::HostMemory::UncommittedGuestBytes();
    {
        Common::HostMemory memory{Backing, Virtual};
        REQUIRE(memory.BackingBasePointer() != nullptr);
        const u64 reserved = Common::HostMemory::UncommittedGuestBytes() - before;
#ifdef _WIN32
        if (memory.VirtualBasePointer() != nullptr) {
            CHECK(reserved == Backing);
            CHECK(memory.UncommittedBytes(0x1000, 0x20000) == 0x20000);
        }
#else
        CHECK(reserved == 0);
        CHECK(memory.UncommittedBytes(0x1000, 0x20000) == 0);
#endif
        REQUIRE(memory.CommitBacking(0x10000, 0x1000));
        REQUIRE(memory.CommitBacking(0x10000, 0x10000));
        if (reserved != 0) {
            CHECK(Common::HostMemory::UncommittedGuestBytes() - before == Backing - 0x10000);
            CHECK(memory.UncommittedBytes(0x1000, 0x20000) == 0x10000);
        }
        Common::HostMemory moved{std::move(memory)};
        REQUIRE(moved.BackingBasePointer() != nullptr);
    }
    CHECK(Common::HostMemory::UncommittedGuestBytes() == before);
}

#ifdef _WIN32
TEST_CASE("Textures leave room for the guest memory still to be committed",
          "[host_memory_commit]") {
    const std::optional<u64> room = Common::GetProcessCommitRoom();
    REQUIRE(room.has_value());
    // More than Windows has left, with 1 GiB for what other programs give back meanwhile.
    const size_t size = Common::AlignUp(*room, size_t{1} << 30) + (size_t{1} << 30);
    Common::HostMemory memory{size, Virtual};
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    CHECK(Common::HostMemory::SpareCommitRoom() == std::optional<u64>{0});
    // Windows itself refuses this, and nothing was taken.
    CHECK_FALSE(memory.HasCommitRoom(size_t{1} << 46));
    CHECK(memory.CommittedBytes() == 0);
    CHECK(memory.HasCommitRoom(0x10000));
}

namespace {
/// Bytes of the guest memory section that Windows holds committed.
size_t CommittedBytes(const Common::HostMemory& memory) {
    const u8* const base = memory.BackingBasePointer();
    const u8* const end = base + memory.BackingSize();
    size_t committed = 0;
    for (const u8* at = base; at < end;) {
        const MEMORY_BASIC_INFORMATION info = Query(at);
        const u8* const region_end =
            (std::min)(static_cast<const u8*>(info.BaseAddress) + info.RegionSize, end);
        if (info.State == MEM_COMMIT) {
            committed += size_t(region_end - at);
        }
        at = region_end;
    }
    return committed;
}
} // namespace
#endif

TEST_CASE("The kernel reports a refused commit of its own memory instead of starting on it",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    auto& buffer = system.DeviceMemory().buffer;
#ifdef _WIN32
    // Whether pages of the section are still only reserved: only then can the committed bytes
    // show that nothing touched a refused page.
    const size_t committed_before = CommittedBytes(buffer);
    const bool reserved = committed_before < buffer.BackingSize();
#endif

    SECTION("Every commit refused") {
        // Persistent exhaustion: the first region outside the user pools is refused, and
        // Initialize must stop before the slab heaps write into it.
        Common::HostMemoryTestAccess::FailCommits(buffer, true);
        CHECK(kernel.Initialize().IsFailure());
#ifdef _WIN32
        if (reserved) {
            // A write to a refused page would have gone through the fault handler, which commits
            // it directly: nothing of the section became committed, so nothing touched it.
            CHECK(CommittedBytes(buffer) == committed_before);
        }
#endif
    }
    SECTION("A later region refused") {
        // The first region commits, the next is refused: Initialize fails, and what was
        // committed stays committed (it is reused by the next attempt).
        Common::HostMemoryTestAccess::FailCommitsAfter(buffer, 1);
        CHECK(kernel.Initialize().IsFailure());
#ifdef _WIN32
        if (reserved) {
            CHECK(CommittedBytes(buffer) > committed_before);
        }
#endif
    }

    // Once the host commits again, the same kernel starts.
    Common::HostMemoryTestAccess::FailCommits(buffer, false);
    REQUIRE(kernel.Initialize().IsSuccess());
    CHECK(kernel.MemoryManager().GetFreeSize(Kernel::KMemoryManager::Pool::Application) != 0);

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

TEST_CASE("A kernel start refused at any of its commits fails whole or starts on backed memory",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    auto& buffer = system.DeviceMemory().buffer;
    // A failed REQUIRE throws: a kernel still up is shut down before System goes, and the
    // bootstrap thread is not left current for later cases.
    bool started = false;
    const auto stop = [&] {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        started = false;
    };
    SCOPE_EXIT {
        if (started) {
            stop();
        }
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    // What a started kernel must hold: the pools' first allocations, made after the kernel's own
    // regions are committed, each on memory of the section.
    const auto check_started = [&] {
        for (const Kernel::KSharedMemory* memory :
             {&kernel.GetFontSharedMem(), &kernel.GetIrsSharedMem(), &kernel.GetTimeSharedMem(),
              &kernel.GetHidBusSharedMem()}) {
            CHECK(memory->IsInitialized());
        }
        Kernel::KPageBuffer* const page = Kernel::KPageBuffer::Allocate(kernel);
        REQUIRE(page != nullptr);
        const u8* const at = reinterpret_cast<const u8*>(page);
        CHECK(at >= buffer.BackingBasePointer());
        CHECK(at < buffer.BackingBasePointer() + buffer.BackingSize());
        Kernel::KPageBuffer::Free(kernel, page);
    };

    // The commits a start makes: the kernel's regions, then the pools' allocations. How many
    // regions there are depends on the memory layout.
    constexpr size_t Unlimited = size_t{1} << 40;
    Common::HostMemoryTestAccess::FailCommitsAfter(buffer, Unlimited);
    started = kernel.Initialize().IsSuccess();
    REQUIRE(started);
    const size_t commits = Unlimited - Common::HostMemoryTestAccess::CommitsLeft(buffer);
    Common::HostMemoryTestAccess::FailCommits(buffer, false);
    check_started();
    stop();
    // At least one region and the page buffer slab heap, before the shared memories.
    REQUIRE(commits >= 10);

    // Each position of the start is refused in turn: the start fails, and the same kernel then
    // starts, or it starts holding only backed memory.
    const auto sweep = [&](auto&& refuse) {
        std::vector<bool> starts;
        for (size_t succeeded = 0; succeeded < commits; ++succeeded) {
            CAPTURE(succeeded);
            refuse(succeeded);
            started = kernel.Initialize().IsSuccess();
            Common::HostMemoryTestAccess::FailCommits(buffer, false);
            starts.push_back(started);
            if (!started) {
                // Nothing of the failed start is left queued: its preemption event, scheduled
                // before the pool allocations, was unscheduled. Time does not move here, so a
                // queued event shows as a next one.
                CHECK_FALSE(system.CoreTiming().Advance().has_value());
                // Once the host commits again, the same kernel starts.
                started = kernel.Initialize().IsSuccess();
                REQUIRE(started);
            }
            check_started();
            CHECK(kernel.MemoryManager().GetFreeSize(Kernel::KMemoryManager::Pool::Application) !=
                  0);
            stop();
        }
        return starts;
    };
    SECTION("Every commit from a point on refused") {
        const std::vector<bool> starts = sweep([&](size_t succeeded) {
            Common::HostMemoryTestAccess::FailCommitsAfter(buffer, succeeded);
        });
        CHECK(starts == Tests::ExpectedKernelStarts(commits, false));
    }
    SECTION("One commit refused") {
        const std::vector<bool> starts = sweep([&](size_t succeeded) {
            Common::HostMemoryTestAccess::FailOneCommitAfter(buffer, succeeded);
        });
        CHECK(starts == Tests::ExpectedKernelStarts(commits, true));
    }
}
