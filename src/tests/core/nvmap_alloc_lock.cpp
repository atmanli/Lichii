// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/acc/acc.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "tests/core/system_test_context.h"

namespace {

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

} // namespace

TEST_CASE("nvmap IocAlloc refuses a range that cannot be shared with a device", "[core][nvdrv]") {
    // Regression test: IocAlloc used to soft-assert when LockForMapDeviceAddressSpace
    // failed and fall through, leaving the handle "allocated" with nothing mapped behind
    // it. The guest then read its own buffer through unmapped memory until its CPU died
    // (Mario Kart 8 Deluxe boot crash). The alloc must fail, the handle must be handed
    // back unallocated, and the handle must still be freed without a device-space unlock.
    ScopedSystemTestContext context;
    HeadlessWindow window;
    Core::System system{Service::Account::ProfileStorage::Scratch};
    Service::AM::FrontendAppletParameters launch{};
    system.Load(window, {}, launch);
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
    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {},
                                      0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT {
        process->Close(kernel);
    };
    Kernel::KProcessAddress heap{};
    REQUIRE(process->GetPageTable().SetMaxHeapSize(0x4000).IsSuccess());
    REQUIRE(process->GetPageTable().SetHeapSize(&heap, 0x4000).IsSuccess());

    Service::Nvidia::NvCore::Container container{system.Host1x()};
    Service::Nvidia::Devices::nvmap device{system, container};
    const auto session = container.OpenSession(process);
    constexpr Service::Nvidia::DeviceFD fd{1};
    device.OnOpen(session, fd);

    Service::Nvidia::Devices::nvmap::IocCreateParams create{};
    create.size = 0x2000;
    REQUIRE(device.IocCreate(create) == Service::Nvidia::NvResult::Success);
    REQUIRE(create.handle != 0);

    Service::Nvidia::Devices::nvmap::IocAllocParams alloc{};
    alloc.handle = create.handle;
    alloc.align = 0x1000;
    alloc.address = GetInteger(heap);
    // Heap pages are read/write and cannot be shared with a device, so the lock fails.
    CHECK(device.IocAlloc(alloc, fd) == Service::Nvidia::NvResult::InvalidState);
    // A retry reaches the lock again instead of dying on "already allocated".
    CHECK(device.IocAlloc(alloc, fd) == Service::Nvidia::NvResult::InvalidState);
    // The never-locked handle is freed without touching the device address space.
    Service::Nvidia::Devices::nvmap::IocFreeParams free{};
    free.handle = create.handle;
    CHECK(device.IocFree(free, fd) == Service::Nvidia::NvResult::Success);
}
