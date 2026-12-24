// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/loader/loader.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/gpu.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"

namespace {

class MappingWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

// ProgramMetadata::GetDefault's values in an NPDM of the Switch 2 layout: its ACID at 0x100, 0x100
// bytes longer than Switch 1's, and its ACI0 at 0x500.
FileSys::ProgramMetadata Switch2Metadata() {
    std::vector<u8> bytes(0x580);
    const auto put = [&](size_t offset, u32 value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    std::memcpy(bytes.data(), "META", 4);
    bytes[0xC] = 0x7; // 64-bit, 39-bit address space
    bytes[0xE] = 0x2c;
    put(0x1C, 0x100000);
    put(0x70, 0x500);
    put(0x74, 0x64);
    put(0x78, 0x100);
    put(0x7C, 0x400);
    std::memcpy(bytes.data() + 0x400, "ACID", 4);
    put(0x420, 0x340);
    put(0x424, 0x2C);
    std::memcpy(bytes.data() + 0x500, "ACI0", 4);
    put(0x520, 0x40);
    put(0x524, 0x1C);
    put(0x530, 0x60);
    put(0x534, 4);
    put(0x560, 0x30043F7);
    FileSys::ProgramMetadata metadata;
    REQUIRE(metadata.Load(std::make_shared<FileSys::VectorVfsFile>(std::move(bytes),
                                                                   "main.npdm")) ==
            Loader::ResultStatus::Success);
    REQUIRE(metadata.IsSwitch2());
    return metadata;
}

// A list whose acquire waits for a value that nothing releases.
Tegra::CommandList UnmetAcquire() {
    using Tegra::BufferMethods;
    constexpr u32 acquire_equal = 1;
    return Tegra::CommandList{boost::container::small_vector<Tegra::CommandHeader, 512>{
        Tegra::BuildCommandHeader(BufferMethods::SemaphoreAddressHigh, 4,
                                  Tegra::SubmissionMode::Increasing),
        {0},
        {0x10000},
        {0x1234},
        {acquire_equal},
    }};
}

} // namespace

TEST_CASE("A closed session's address space hears of no more Switch 2 mappings",
          "[core][nvdrv][nx2_closed_session]") {
    using namespace Service::Nvidia;
    using Devices::Nx2GpuMemoryRegistry;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    MappingWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 size = 0x4000;
    struct Program {
        Kernel::KProcess* process{};
        u64 heap{};
    };
    const auto start = [&](const FileSys::ProgramMetadata& metadata) {
        Program program{.process = Kernel::KProcess::Create(kernel)};
        REQUIRE(program.process);
        REQUIRE(program.process
                    ->LoadFromMetadata(kernel, metadata, 0x1000, {}, 0)
                    .IsSuccess());
        Kernel::KProcess::Register(kernel, program.process);
        auto& table = program.process->GetPageTable();
        Kernel::KProcessAddress heap{};
        REQUIRE(table.SetMaxHeapSize(size).IsSuccess());
        REQUIRE(table.SetHeapSize(&heap, size).IsSuccess());
        program.heap = GetInteger(heap);
        return program;
    };
    const bool switch2 = GENERATE(true, false);
    const Program applet = start(switch2 ? Switch2Metadata() : FileSys::ProgramMetadata::GetDefault());
    const Program next = start(Switch2Metadata());
    SCOPE_EXIT {
        applet.process->Close(kernel);
        next.process->Close(kernel);
    };

    auto module = std::make_unique<Module>(system);
    Devices::g_nx2_driver = true;
    SCOPE_EXIT {
        module.reset();
        Devices::g_nx2_driver = false;
        Nx2GpuMemoryRegistry::Get().Reset();
    };
    auto& container = module->GetContainer();
    auto& smmu = system.Host1x().MemoryManager();
    auto& registry = Nx2GpuMemoryRegistry::Get();

    const auto session = container.OpenSession(applet.process);
    const DeviceFD fd = module->Open("/dev/nvhost-as-gpu", session);
    Ioctl alloc_as_ex{};
    alloc_as_ex.group.Assign('A');
    alloc_as_ex.cmd.Assign(9);
    std::array<u8, 40> params{};
    REQUIRE(module->Ioctl1(fd, alloc_as_ex, params, params) == NvResult::Success);

    registry.Register(applet.heap, size / 2);
    const auto mapped = registry.DeviceAddressOf(applet.heap);
    if (!switch2) {
        // A Switch 1 library applet over the game: the game's mappings are none of its own.
        CHECK_FALSE(mapped);
        container.CloseSession(session);
        return;
    }
    REQUIRE(mapped);
    CHECK(smmu.GetPointer<u8>(*mapped) != nullptr);

    // The applet exits without closing its address space.
    container.CloseSession(session);

    SECTION("with no process in its place") {
        registry.Register(applet.heap + size / 2, size / 2);
    }
    SECTION("with another process in its place") {
        const auto reused = container.OpenSession(next.process);
        CHECK(reused.id == session.id);
        registry.Register(next.heap + size / 2, size / 2);
        CHECK_FALSE(registry.DeviceAddressOf(next.heap + size / 2));
        container.CloseSession(reused);
    }
}

TEST_CASE("A closed GPU channel drops the work it is suspended on",
          "[core][nvdrv][closed_channel]") {
    using namespace Service::Nvidia;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    MappingWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    // A Switch 1 library applet over a Switch 2 game, and a Switch 2 program.
    const bool switch2 = GENERATE(false, true);
    CAPTURE(switch2);
    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process
                ->LoadFromMetadata(kernel,
                                   switch2 ? Switch2Metadata()
                                           : FileSys::ProgramMetadata::GetDefault(),
                                   0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT { process->Close(kernel); };

    auto module = std::make_unique<Module>(system);
    Devices::g_nx2_driver = true;
    Tegra::g_nx2_ampere = true;
    auto& gpu = system.GPU();
    SCOPE_EXIT {
        // As at a shutdown: the GPU thread stops before the services go.
        gpu.NotifyShutdown();
        module.reset();
        Devices::g_nx2_driver = false;
        Tegra::g_nx2_ampere = false;
        Devices::Nx2GpuMemoryRegistry::Get().Reset();
    };
    gpu.Start();

    const auto ioctl = [&](DeviceFD fd, char group, u32 cmd, auto& params) {
        Ioctl command{};
        command.group.Assign(group);
        command.cmd.Assign(cmd);
        const std::span<u32> words{params};
        const std::span<u8> bytes{reinterpret_cast<u8*>(words.data()), words.size_bytes()};
        return module->Ioctl1(fd, command, bytes, bytes);
    };
    struct Channel {
        DeviceFD address_space_fd;
        DeviceFD fd;
        std::shared_ptr<Tegra::Control::ChannelState> state;
    };
    auto& container = module->GetContainer();
    const auto open = [&](NvCore::SessionId session) {
        Channel channel{.address_space_fd = module->Open("/dev/nvhost-as-gpu", session),
                        .fd = module->Open("/dev/nvhost-gpu", session),
                        .state = gpu.Channels().back()};
        std::array<u32, 10> address_space{};
        REQUIRE(ioctl(channel.address_space_fd, 'A', 0x9, address_space) == NvResult::Success);
        std::array<u32, 1> bind{static_cast<u32>(channel.fd)};
        REQUIRE(ioctl(channel.address_space_fd, 'A', 0x1, bind) == NvResult::Success);
        std::array<u32, 8> gpfifo{};
        REQUIRE(ioctl(channel.fd, 'H', 0x1a, gpfifo) == NvResult::Success);
        REQUIRE(channel.state->initialized);
        REQUIRE(channel.state->UsesAmpere() == switch2);
        return channel;
    };
    // An empty submit that asks for the fence of its end.
    const auto submit = [&](const Channel& channel) {
        constexpr u32 fence_increment = 1U << 1;
        std::array<u32, 6> params{0, 0, 0, fence_increment, 0, 0};
        REQUIRE(ioctl(channel.fd, 'H', 0x8, params) == NvResult::Success);
        return std::pair{params[4], params[5]};
    };
    const auto finish = [&] { REQUIRE(gpu.RunOnGpuThreadSync([] {})); };

    const auto session = container.OpenSession(process);
    Channel channel = open(session);
    const std::weak_ptr<Tegra::MemoryManager> address_space =
        channel.state->memory_manager->weak_from_this();
    auto& values = system.Host1x().GetSyncpointManager();
    auto& syncpoints = container.GetSyncpointManager();

    const auto [id, done] = submit(channel);
    finish();
    REQUIRE(values.GetHostSyncpointValue(id) == done);

    u32 last = done;
    const auto suspend = [&] {
        gpu.PushGPUEntries(channel.state->bind_id, UnmetAcquire());
        last = submit(channel).second;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (!gpu.HasSuspendedChannels() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        REQUIRE(gpu.HasSuspendedChannels());
        REQUIRE(values.GetHostSyncpointValue(id) == done);
    };
    bool open_session = true;
    SECTION("closed after its address space, while suspended") {
        suspend();
        REQUIRE(module->Close(channel.address_space_fd) == NvResult::Success);
        // The suspended channel still reads its semaphore through it.
        finish();
        CHECK_FALSE(address_space.expired());
        CHECK(gpu.HasSuspendedChannels());
        REQUIRE(module->Close(channel.fd) == NvResult::Success);
    }
    SECTION("closed with all its work done") {
        last = submit(channel).second;
        REQUIRE(module->Close(channel.fd) == NvResult::Success);
        REQUIRE(module->Close(channel.address_space_fd) == NvResult::Success);
    }
    SECTION("left open by a program that exits") {
        suspend();
        const auto again = container.OpenSession(process);
        REQUIRE(again.id == session.id);
        module->CloseSession(again);
        finish();
        CHECK(gpu.HasSuspendedChannels());
        module->CloseSession(session);
        open_session = false;
    }
    finish();
    CHECK_FALSE(gpu.HasSuspendedChannels());
    CHECK(channel.state->memory_manager == nullptr);
    // The dropped increments count as done, for whoever waits for them, and no others do.
    CHECK(values.GetHostSyncpointValue(id) == last);
    CHECK(values.GetGuestSyncpointValue(id) == last);
    CHECK_FALSE(syncpoints.IsSyncpointAllocated(id));

    // The next channel works, on the syncpoint the closed one gave back.
    const auto next_session = container.OpenSession(process);
    const Channel next = open(next_session);
    const auto [next_id, next_done] = submit(next);
    CHECK(next_id == id);
    CHECK(next_done == last + 2);
    finish();
    CHECK(values.GetHostSyncpointValue(next_id) == next_done);
    // Nothing binds the closed one's address space now. A program that exits leaves its file open.
    CHECK(address_space.expired() == open_session);
    module->CloseSession(next_session);
    if (open_session) {
        module->CloseSession(session);
    }
}
