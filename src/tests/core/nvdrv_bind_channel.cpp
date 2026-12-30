// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>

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
        address_space = Open("/dev/nvhost-as-gpu");
        channel = Open("/dev/nvhost-gpu");
        std::array<u8, 40> defaults{};
        REQUIRE(Send(address_space, 'A', 9, defaults) == NvResult::Success);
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

    NvResult Bind(DeviceFD fd) {
        std::array<u8, sizeof(fd)> params;
        std::memcpy(params.data(), &fd, sizeof(fd));
        return Send(address_space, 'A', 1, params);
    }

    /// Whether the channel has an address space. Its queue is only set up then, and only once.
    bool IsBound() {
        const auto set_up = [this] {
            std::array<u8, 32> params{};
            return Send(channel, 'H', 0x1a, params);
        };
        REQUIRE(set_up() == NvResult::Success);
        return set_up() == NvResult::AlreadyAllocated;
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
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    Kernel::KProcess* process{};
    NvCore::SessionId session{};

public:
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
