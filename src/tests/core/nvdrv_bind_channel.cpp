// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nvdisp_disp0.h"
#include "core/hle/service/nvdrv/devices/nvhost_gpu.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"

namespace {

using namespace Service::Nvidia;

class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// The driver with an address space and a channel of one process.
class Fixture {
public:
    Fixture() {
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        REQUIRE(system.Initialize());
        auto& kernel = system.Kernel();
        bootstrap.emplace(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&*bootstrap);
        REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
        process = Kernel::KProcess::Create(kernel);
        REQUIRE(process);
        REQUIRE(
            process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
        Kernel::KProcess::Register(kernel, process);
        module = std::make_unique<Module>(system);
        session = module->GetContainer().OpenSession(process);
        address_space = OpenAddressSpace();
        channel = Open("/dev/nvhost-gpu");
    }
    ~Fixture() {
        auto& kernel = system.Kernel();
        module->GetContainer().CloseSession(session);
        module.reset();
        process->Close(kernel);
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&*bootstrap);
        Settings::values.renderer_backend.SetValue(backend);
    }

    DeviceFD Open(const char* name) {
        const DeviceFD fd = module->Open(name, session);
        REQUIRE(fd != INVALID_NVDRV_FD);
        return fd;
    }

    /// An address space that is set up.
    DeviceFD OpenAddressSpace() {
        const DeviceFD fd = Open("/dev/nvhost-as-gpu");
        std::array<u8, 40> defaults{};
        REQUIRE(Send(fd, 'A', 9, defaults) == NvResult::Success);
        return fd;
    }

    NvResult Bind(DeviceFD fd) {
        return Bind(address_space, fd);
    }
    NvResult Bind(DeviceFD space, DeviceFD fd) {
        std::array<u8, sizeof(fd)> params;
        std::memcpy(params.data(), &fd, sizeof(fd));
        return Send(space, 'A', 1, params);
    }

    /// Hands the channel one word of commands, at an address nothing maps.
    NvResult Submit() {
        return Submit(channel);
    }
    NvResult Submit(DeviceFD fd) {
        Tegra::CommandListHeader entry{};
        entry.addr.Assign(0x10000);
        entry.size.Assign(1);
        const u32 num_entries = 1;
        std::array<u8, 32> params{};
        std::memcpy(params.data() + 8, &num_entries, sizeof(num_entries));
        std::memcpy(params.data() + 24, &entry, sizeof(entry));
        return Send(fd, 'H', 0x8, params);
    }

    /// Starts the GPU thread. Returns whether it ran all that was queued.
    bool RunQueued() {
        const auto done = std::make_shared<std::promise<void>>();
        system.GPU().RunInOrder([done] { done->set_value(); });
        system.GPU().Start();
        return done->get_future().wait_for(std::chrono::seconds{20}) == std::future_status::ready;
    }

    /// Whether the channel has an address space. Its queue is only set up then, and only once.
    bool IsBound() {
        REQUIRE(SetUpQueue(channel) == NvResult::Success);
        return SetUpQueue(channel) == NvResult::AlreadyAllocated;
    }
    NvResult SetUpQueue(DeviceFD fd) {
        std::array<u8, 32> params{};
        return Send(fd, 'H', 0x1a, params);
    }

private:
    NvResult Send(DeviceFD fd, u32 group, u32 number, std::span<u8> params) {
        Ioctl command{};
        command.group.Assign(group);
        command.cmd.Assign(number);
        return module->Ioctl1(fd, command, params, params);
    }

    const Settings::RendererBackend backend{Settings::values.renderer_backend.GetValue()};
    ScopedSystemTestContext environment;
    Window window;
    NvCore::SessionId session{};

public:
    Core::System system;

private:
    std::optional<Kernel::KThread> bootstrap;

public:
    Kernel::KProcess* process{};
    std::unique_ptr<Module> module;
    DeviceFD address_space{};
    DeviceFD channel{};
};

} // namespace

TEST_CASE("A GPU address space binds a channel", "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    CHECK_FALSE(f.IsBound());
    CHECK(f.Bind(f.channel) == NvResult::Success);
    CHECK(f.IsBound());
}

TEST_CASE("A GPU address space binds no other device", "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    // A Switch 2 driver opens the last one
    for (const char* const name :
         {"/dev/nvmap", "/dev/nvhost-ctrl", "/dev/nvhost-ctrl-gpu", "/dev/nvdisp_disp0",
          "/dev/nvhost-nvjpg", "/dev/nvhost-as-gpu", "/dev/nvhost-tsg-gpu"}) {
        CAPTURE(name);
        CHECK(f.Bind(f.Open(name)) == NvResult::BadValue);
    }
    CHECK(f.Bind(f.address_space) == NvResult::BadValue);
    CHECK_FALSE(f.IsBound());
}

TEST_CASE("A GPU address space binds no closed device", "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    const DeviceFD closed = f.Open("/dev/nvhost-gpu");
    REQUIRE(f.module->Close(closed) == NvResult::Success);
    CHECK(f.Bind(closed) == NvResult::BadValue);
    CHECK(f.Bind(closed + 1) == NvResult::BadValue);
    CHECK(f.Bind(INVALID_NVDRV_FD) == NvResult::BadValue);
    CHECK_FALSE(f.IsBound());
}

TEST_CASE("The driver gives an open device only as what it is",
          "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    const DeviceFD nvmap = f.Open("/dev/nvmap");
    const DeviceFD display = f.Open("/dev/nvdisp_disp0");
    CHECK(f.module->GetDevice<Devices::nvhost_gpu>(f.channel) != nullptr);
    CHECK(f.module->GetDevice<Devices::nvmap>(nvmap) != nullptr);
    CHECK(f.module->GetDevice<Devices::nvdisp_disp0>(display) != nullptr);
    CHECK(f.module->GetDevice<Devices::nvhost_gpu>(nvmap) == nullptr);
    CHECK(f.module->GetDevice<Devices::nvmap>(display) == nullptr);
    CHECK(f.module->GetDevice<Devices::nvdisp_disp0>(f.channel) == nullptr);
}

TEST_CASE("A channel keeps its address space after the guest closes it",
          "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    REQUIRE(f.Bind(f.channel) == NvResult::Success);
    REQUIRE(f.Submit() == NvResult::Success);
    REQUIRE(f.module->Close(f.address_space) == NvResult::Success);
    // It takes no more commands, but runs those it has. ASan tells if the memory manager is gone
    CHECK(f.Submit() == NvResult::BadValue);
    CHECK(f.RunQueued());
}

TEST_CASE("A channel takes no commands if its address space closed before the first",
          "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    REQUIRE(f.Bind(f.channel) == NvResult::Success);
    REQUIRE(f.module->Close(f.address_space) == NvResult::Success);
    CHECK(f.Submit() == NvResult::BadValue);
}

TEST_CASE("A channel has one address space", "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    const DeviceFD other = f.OpenAddressSpace();
    REQUIRE(f.Bind(f.channel) == NvResult::Success);
    CHECK(f.Bind(other, f.channel) == NvResult::BadValue);
    CHECK(f.Bind(f.channel) == NvResult::BadValue);
    CHECK(f.Submit() == NvResult::Success);

    // It keeps the first one, and lets it go when it goes itself
    auto first = std::make_shared<Tegra::MemoryManager>(f.system);
    auto second = std::make_shared<Tegra::MemoryManager>(f.system);
    const std::weak_ptr<Tegra::MemoryManager> alive = first;
    auto channel = std::make_unique<Tegra::Control::ChannelState>(1);
    CHECK(channel->BindAddressSpace(first));
    CHECK_FALSE(channel->BindAddressSpace(second));
    CHECK(channel->memory_manager == first.get());
    first.reset();
    CHECK_FALSE(alive.expired());
    channel.reset();
    CHECK(alive.expired());
}

TEST_CASE("Of two address spaces that bind a channel at once, it keeps one",
          "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    const std::array spaces{f.address_space, f.OpenAddressSpace()};
    std::array<DeviceFD, 48> channels;
    std::ranges::generate(channels, [&] { return f.Open("/dev/nvhost-gpu"); });
    std::array<std::array<NvResult, channels.size()>, 2> results;
    std::barrier start{2};
    const auto bind = [&](size_t space) {
        for (size_t i = 0; i < channels.size(); ++i) {
            start.arrive_and_wait();
            results[space][i] = f.Bind(spaces[space], channels[i]);
        }
    };
    std::thread other{bind, 1};
    bind(0);
    other.join();

    // A channel whose own address space is closed takes no commands
    REQUIRE(f.module->Close(spaces[0]) == NvResult::Success);
    for (size_t i = 0; i < channels.size(); ++i) {
        CAPTURE(i);
        const bool first = results[0][i] == NvResult::Success;
        const bool second = results[1][i] == NvResult::Success;
        CHECK(first != second);
        CHECK((f.Submit(channels[i]) == NvResult::Success) == second);
    }
}

TEST_CASE("A channel's queue is set up once when two calls ask for it",
          "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    std::array<DeviceFD, 48> channels;
    std::array<std::array<NvResult, channels.size()>, 2> results;
    for (DeviceFD& channel : channels) {
        channel = f.Open("/dev/nvhost-gpu");
        REQUIRE(f.Bind(channel) == NvResult::Success);
    }
    std::barrier start{2};
    const auto set_up = [&](size_t thread) {
        for (size_t i = 0; i < channels.size(); ++i) {
            start.arrive_and_wait();
            results[thread][i] = f.SetUpQueue(channels[i]);
        }
    };
    std::thread other{set_up, 1};
    set_up(0);
    other.join();
    for (size_t i = 0; i < channels.size(); ++i) {
        CAPTURE(i);
        CHECK((results[0][i] == NvResult::Success) != (results[1][i] == NvResult::Success));
        CHECK((results[0][i] == NvResult::AlreadyAllocated) !=
              (results[1][i] == NvResult::AlreadyAllocated));
    }
}

TEST_CASE("A channel without an address space takes no commands",
          "[core][nvdrv][nvdrv_bind_channel]") {
    Fixture f;
    CHECK(f.Submit() == NvResult::BadValue);
    // One that isn't set up can't be bound, and doesn't take the place of the right one
    CHECK(f.Bind(f.Open("/dev/nvhost-as-gpu"), f.channel) == NvResult::BadValue);
    CHECK(f.Submit() == NvResult::BadValue);
    CHECK(f.Bind(f.channel) == NvResult::Success);
    CHECK(f.Submit() == NvResult::Success);
}
