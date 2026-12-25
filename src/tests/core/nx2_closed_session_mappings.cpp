// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <memory>
#include <span>
#include <thread>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/switch2_metadata.h"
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

TEST_CASE("A Switch 1 applet over a Switch 2 game gets Maxwell channels of its own",
          "[core][nvdrv][applet_channel]") {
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

    const auto start = [&](const FileSys::ProgramMetadata& metadata) {
        auto* const process = Kernel::KProcess::Create(kernel);
        REQUIRE(process);
        REQUIRE(process->LoadFromMetadata(kernel, metadata, 0x1000, {}, 0).IsSuccess());
        Kernel::KProcess::Register(kernel, process);
        return process;
    };
    auto* const game = start(Switch2Metadata());
    auto* const applet = start(FileSys::ProgramMetadata::GetDefault());
    SCOPE_EXIT {
        game->Close(kernel);
        applet->Close(kernel);
    };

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
        DeviceFD fd;
        std::shared_ptr<Tegra::Control::ChannelState> state;
    };
    const auto open = [&](Kernel::KProcess* process) {
        const auto session = module->GetContainer().OpenSession(process);
        const DeviceFD address_space_fd = module->Open("/dev/nvhost-as-gpu", session);
        Channel channel{.fd = module->Open("/dev/nvhost-gpu", session),
                        .state = gpu.Channels().back()};
        std::array<u32, 10> address_space{};
        REQUIRE(ioctl(address_space_fd, 'A', 0x9, address_space) == NvResult::Success);
        std::array<u32, 1> bind{static_cast<u32>(channel.fd)};
        REQUIRE(ioctl(address_space_fd, 'A', 0x1, bind) == NvResult::Success);
        std::array<u32, 8> gpfifo{};
        REQUIRE(ioctl(channel.fd, 'H', 0x1a, gpfifo) == NvResult::Success);
        REQUIRE(channel.state->initialized);
        return channel;
    };
    const Channel game_channel = open(game);
    const Channel applet_channel = open(applet);
    CHECK(game_channel.state->UsesAmpere());
    CHECK(game_channel.state->memory_manager->UsesNativeTiling());
    CHECK_FALSE(applet_channel.state->UsesAmpere());
    CHECK_FALSE(applet_channel.state->memory_manager->UsesNativeTiling());

    // The applet waits for a value nothing has released yet. The game shares the GPU thread, and
    // its work goes on.
    using Tegra::BufferMethods;
    gpu.PushGPUEntries(
        applet_channel.state->bind_id,
        Tegra::CommandList{boost::container::small_vector<Tegra::CommandHeader, 512>{
            Tegra::BuildCommandHeader(BufferMethods::SemaphoreAddressHigh, 2,
                                      Tegra::SubmissionMode::Increasing),
            {0},
            {0x10000},
            Tegra::BuildCommandHeader(BufferMethods::SemaphoreAcquire, 1,
                                      Tegra::SubmissionMode::Increasing),
            {0x1234},
        }});
    constexpr u32 fence_increment = 1U << 1;
    std::array<u32, 6> submit{0, 0, 0, fence_increment, 0, 0};
    REQUIRE(ioctl(game_channel.fd, 'H', 0x8, submit) == NvResult::Success);
    const auto& syncpoints = system.Host1x().GetSyncpointManager();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (syncpoints.GetHostSyncpointValue(submit[4]) != submit[5] &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    CHECK(syncpoints.GetHostSyncpointValue(submit[4]) == submit[5]);
    CHECK(gpu.HasSuspendedChannels());
}
