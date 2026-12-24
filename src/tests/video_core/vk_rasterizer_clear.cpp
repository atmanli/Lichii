// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "core/frontend/emu_window.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_fast_draw.h"

// Last: on Linux the Vulkan headers bring Xlib's macros, which break enumerators in the others.
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;
namespace FastDraw = VideoCommon::Nx2FastDraw;

class HeadlessContext final : public Core::Frontend::GraphicsContext {};

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<HeadlessContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

constexpr DAddr TargetDevice = 0x10000;
constexpr GPUVAddr TargetGpu = 0x100000;
constexpr u32 MappedSize = 0x40000;
// One GOB of 4-byte texels.
constexpr u32 Width = 16;
constexpr u32 Height = 8;

// What the pipeline cache tells the engines about the device: other tests expect the defaults.
struct DynamicStateGuard {
    ~DynamicStateGuard() {
        FastDraw::g_dynamic_vertex_input = vertex_input;
        FastDraw::g_dynamic_vertex_streams = vertex_streams;
        FastDraw::g_dynamic_state_mask = state_mask;
    }
    const bool vertex_input = FastDraw::g_dynamic_vertex_input;
    const bool vertex_streams = FastDraw::g_dynamic_vertex_streams;
    const u8 state_mask = FastDraw::g_dynamic_state_mask;
};

// The Vulkan rasterizer on a channel of its own, with guest memory behind a colour target.
// Make it on the heap: its buffer cache alone has a page table of 4 MiB, and the main stack on
// Windows is 1 MiB.
struct Fixture {
    Fixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, MappedSize);
        for (u64 page = 0; page < MappedSize / 0x1000; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device_memory.RegisterProcess(&process->GetMemory());
        rasterizer.emplace(window, gpu, device_memory, *test.device, allocator, tracker, scheduler);
        device_memory.BindInterface(&*rasterizer);
        device_memory.Map(TargetDevice, 0x10000, MappedSize, asid);
        memory = std::make_shared<Tegra::MemoryManager>(system, device_memory, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&*rasterizer);
        memory->Map(TargetGpu, TargetDevice, 0x10000, Tegra::PTEKind::PITCH, true);
        channel.memory_manager = memory.get();
        channel.Init(system, 0);
        channel.BindRasterizer(&*rasterizer);
        rasterizer->InitializeChannel(channel);
        rasterizer->BindChannel(channel);
    }

    ~Fixture() {
        scheduler.Finish();
        rasterizer->ReleaseChannel(channel.bind_id);
        channel.payload.reset();
        memory.reset();
        device_memory.Unmap(TargetDevice, MappedSize);
        rasterizer.reset();
        device_memory.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    Maxwell& Regs() {
        return channel.payload->maxwell_3d.regs;
    }

    // Binds the target as the only one. Its format is all the guest says about the value's type.
    void Bind(Tegra::RenderTargetFormat format) {
        auto& regs = Regs();
        auto& rt = regs.rt[0];
        rt.address_high = static_cast<u32>(TargetGpu >> 32);
        rt.address_low = static_cast<u32>(TargetGpu);
        rt.width = Width;
        rt.height = Height;
        rt.format = format;
        rt.tile_mode = {};
        rt.depth.Assign(1);
        regs.rt_control = {};
        regs.rt_control.count.Assign(1);
        regs.surface_clip.width.Assign(Width);
        regs.surface_clip.height.Assign(Height);
        channel.payload->maxwell_3d.dirty.flags.set();
    }

    // Writes the bits of `value` to the clear registers and clears the channels in `mask`.
    template <typename T>
    void Clear(const std::array<T, 4>& value, u32 mask) {
        auto& regs = Regs();
        static_assert(sizeof(value) == sizeof(regs.clear_color));
        std::memcpy(regs.clear_color.data(), value.data(), sizeof(value));
        regs.clear_surface.raw = mask << 2;
        rasterizer->Clear(1);
    }

    // The target's first texel, once its image is back in guest memory.
    std::array<u8, 4> ReadTexel() {
        rasterizer->FlushRegion(TargetDevice, Width * Height * 4,
                                VideoCommon::CacheType::TextureCache);
        std::array<u8, 4> texel;
        std::memcpy(texel.data(), bytes, texel.size());
        return texel;
    }

    DynamicStateGuard dynamic_state;
    ScopedSystemTestContext context;
    VideoCore::Tests::VulkanTestDevice test;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::GPU gpu{system, false, false};
    HeadlessWindow window;
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    std::optional<Vulkan::RasterizerVulkan> rasterizer;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    std::shared_ptr<Tegra::MemoryManager> memory;
    Tegra::Control::ChannelState channel{0};
    u8* bytes{};
};

using Texel = std::array<u8, 4>;
constexpr u32 AllChannels = 0xF;

} // Anonymous namespace

// The clear value was read as a float and scaled by the size of the format: a guest that cleared
// an unsigned target to 7 got 0, and one that cleared a signed target to 0 got -7.
TEST_CASE("A clear of an integer target writes the integers in the registers",
          "[video_core][vulkan][rasterizer_clear]") {
    const auto f = std::make_unique<Fixture>();
    SECTION("unsigned") {
        f->Bind(Tegra::RenderTargetFormat::A8B8G8R8_UINT);
        f->Clear(std::array<u32, 4>{7, 9, 200, 255}, AllChannels);
        CHECK(f->ReadTexel() == Texel{7, 9, 200, 255});
        // R and B only.
        f->Clear(std::array<u32, 4>{1, 2, 3, 4}, 0x5);
        CHECK(f->ReadTexel() == Texel{1, 9, 3, 255});
        // The masked clear leaves its render pass open, and the next clear is made inside it.
        f->Clear(std::array<u32, 4>{5, 6, 7, 8}, 0x5);
        f->Clear(std::array<u32, 4>{11, 12, 13, 14}, AllChannels);
        CHECK(f->ReadTexel() == Texel{11, 12, 13, 14});
    }
    SECTION("signed") {
        f->Bind(Tegra::RenderTargetFormat::A8B8G8R8_SINT);
        f->Clear(std::array<s32, 4>{-7, 9, -128, 127}, AllChannels);
        CHECK(f->ReadTexel() == Texel{0xF9, 9, 0x80, 0x7F});
        // G and A only.
        f->Clear(std::array<s32, 4>{1, -2, 3, -4}, 0xA);
        CHECK(f->ReadTexel() == Texel{0xF9, 0xFE, 0x80, 0xFC});
    }
    SECTION("signed zero") {
        f->Bind(Tegra::RenderTargetFormat::A8B8G8R8_SINT);
        f->Clear(std::array<s32, 4>{5, 5, 5, 5}, AllChannels);
        f->Clear(std::array<s32, 4>{}, AllChannels);
        CHECK(f->ReadTexel() == Texel{});
    }
}

TEST_CASE("A clear of a normalized target writes the floats in the registers",
          "[video_core][vulkan][rasterizer_clear]") {
    const auto f = std::make_unique<Fixture>();
    f->Bind(Tegra::RenderTargetFormat::A8B8G8R8_UNORM);
    f->Clear(std::array{1.0f, 0.0f, 0.2f, 1.0f}, AllChannels);
    CHECK(f->ReadTexel() == Texel{255, 0, 51, 255});
    f->Clear(std::array{0.0f, 1.0f, 1.0f, 0.0f}, 0x3);
    CHECK(f->ReadTexel() == Texel{0, 255, 51, 255});
}
