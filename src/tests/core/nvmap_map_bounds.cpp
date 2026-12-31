// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <span>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Service::Nvidia;

class BoundsWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

// The nvhost-as-gpu ioctl layouts, private to the device.
struct AllocAsEx {
    u32 flags;
    s32 as_fd;
    u32 big_page_size;
    u32 reserved;
    u64 va_range_start;
    u64 va_range_end;
    u64 va_range_split;
};
static_assert(sizeof(AllocAsEx) == 40);

struct MapBufferEx {
    u32 flags;
    u32 kind;
    u32 handle;
    u32 page_size;
    s64 buffer_offset;
    u64 mapping_size;
    s64 offset;
};
static_assert(sizeof(MapBufferEx) == 40);

struct AllocSpace {
    u32 pages;
    u32 page_size;
    u32 flags;
    u32 reserved;
    u64 offset;
};
static_assert(sizeof(AllocSpace) == 24);

template <typename T>
NvResult Call(Module& module, DeviceFD fd, u32 command, T& params) {
    const std::span bytes{reinterpret_cast<u8*>(&params), sizeof(T)};
    return module.Ioctl1(fd, {.raw = command}, bytes, bytes);
}

} // namespace

TEST_CASE("nvhost-as-gpu maps up to a handle's aligned size", "[core][nvdrv][nvmap_map_bounds]") {
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(backend);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    BoundsWindow window;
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
    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT {
        process->Close(kernel);
    };
    auto& table = process->GetPageTable();
    Kernel::KProcessAddress heap{};
    constexpr u32 heap_size = 0x200000;
    REQUIRE(table.SetMaxHeapSize(heap_size).IsSuccess());
    REQUIRE(table.SetHeapSize(&heap, heap_size).IsSuccess());

    Module module{system};
    const auto session = module.GetContainer().OpenSession(process);
    const DeviceFD nvmap_fd = module.Open("/dev/nvmap", session);
    const DeviceFD as_fd = module.Open("/dev/nvhost-as-gpu", session);
    SCOPE_EXIT {
        module.Close(as_fd);
        module.Close(nvmap_fd);
        module.GetContainer().CloseSession(session);
    };

    AllocAsEx space{};
    space.big_page_size = 0x10000;
    REQUIRE(Call(module, as_fd, 0x4109, space) == NvResult::Success);

    // 0x11000 bytes aligned to 64 KiB: the handle covers 0x20000.
    Devices::nvmap::IocCreateParams create{};
    create.size = 0x11000;
    REQUIRE(Call(module, nvmap_fd, 0x0101, create) == NvResult::Success);
    Devices::nvmap::IocAllocParams alloc{};
    alloc.handle = create.handle;
    alloc.address = GetInteger(heap);
    alloc.align = 0x10000;
    REQUIRE(Call(module, nvmap_fd, 0x0104, alloc) == NvResult::Success);

    const auto map = [&](s64 buffer_offset, u64 mapping_size) {
        MapBufferEx params{};
        params.handle = create.handle;
        params.buffer_offset = buffer_offset;
        params.mapping_size = mapping_size;
        return Call(module, as_fd, 0x4106, params);
    };
    // The last big page reaches past the handle's size but not past its aligned size.
    CHECK(map(0, 0x20000) == NvResult::Success);
    CHECK(map(0x10000, 0x10000) == NvResult::Success);
    CHECK(map(0, 0x30000) == NvResult::BadValue);
    CHECK(map(0x20000, 0x10000) == NvResult::BadValue);
    CHECK(map(-0x10000, 0x10000) == NvResult::BadValue);

    // A 4 KiB tail of the handle would be rounded up to a big page that ends past it.
    const auto handle = module.GetContainer().GetNvMapFile().GetHandle(create.handle);
    REQUIRE(handle);
    const auto pins = handle->pins;
    CHECK(map(0x1F000, 0x1000) == NvResult::BadValue);
    CHECK(handle->pins == pins);

    // Fixed mappings, each into its own reserved page.
    const auto map_fixed = [&](u32 page_size, s64 buffer_offset, u64 mapping_size) {
        AllocSpace reserve{};
        reserve.pages = 1;
        reserve.page_size = page_size;
        REQUIRE(Call(module, as_fd, 0x4102, reserve) == NvResult::Success);
        MapBufferEx params{};
        params.flags = 1; // Fixed
        params.handle = create.handle;
        params.buffer_offset = buffer_offset;
        params.mapping_size = mapping_size;
        params.offset = static_cast<s64>(reserve.offset);
        return Call(module, as_fd, 0x4106, params);
    };
    CHECK(map_fixed(0x10000, 0x10000, 0x10000) == NvResult::Success);
    // The same tail fits a small page, but a big page would end past the handle.
    CHECK(map_fixed(0x1000, 0x1F000, 0x1000) == NvResult::Success);
    const auto fixed_pins = handle->pins;
    CHECK(map_fixed(0x10000, 0x1F000, 0x1000) == NvResult::BadValue);
    CHECK(handle->pins == fixed_pins);
}
