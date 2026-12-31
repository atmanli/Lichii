// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/frontend/emu_window.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"

// Last: on Linux the Vulkan headers bring Xlib's macros, which break enumerators in the others.
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

namespace FastDraw = VideoCommon::Nx2FastDraw;
using Tegra::Texture::MsaaMode;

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

// Guest, physical and device addresses are the same.
constexpr DAddr Base = 0x10000;
constexpr GPUVAddr GpuBase = 0x100000;
constexpr u32 MappedSize = 0x40000;
// A page with buffer data first and then the start of an image of 16 KiB.
constexpr DAddr BufferData = Base + 0x2000;
constexpr DAddr Image = BufferData + 0x200;
constexpr u32 ImageWidth = 64;
constexpr u32 ImageHeight = 64;
// An image of one GOB elsewhere, which the GPU copies to the buffer.
constexpr DAddr Source = Base + 0x10000;
constexpr u32 SourceWidth = 16;
constexpr u32 SourceHeight = 8;

// The driver has no memory for the image that a multisampled one is copied out through.
std::atomic<bool> no_msaa_scratch{};
std::atomic<int> refusals{};
PFN_vkGetDeviceProcAddr get_device_proc_addr{};
PFN_vkCreateImage create_image{};

VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice device, const VkImageCreateInfo* info,
                                           const VkAllocationCallbacks* callbacks, VkImage* image) {
    constexpr VkImageUsageFlags attachment =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (no_msaa_scratch && info->samples == VK_SAMPLE_COUNT_1_BIT &&
        (info->usage & ~attachment) == VK_IMAGE_USAGE_TRANSFER_SRC_BIT) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return create_image(device, info, callbacks, image);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    const PFN_vkVoidFunction function = get_device_proc_addr(device, name);
    if (std::strcmp(name, "vkCreateImage") == 0) {
        create_image = reinterpret_cast<PFN_vkCreateImage>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateImage);
    }
    return function;
}

/// Its device is made again, because the memory allocator takes the device's functions then.
struct RefusingTestDevice : VideoCore::Tests::VulkanTestDevice {
    RefusingTestDevice() {
        const VkPhysicalDevice physical = device->GetPhysical();
        get_device_proc_addr = dld.vkGetDeviceProcAddr;
        dld.vkGetDeviceProcAddr = &GetDeviceProcAddr;
        device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld), VK_NULL_HANDLE, dld);
    }
    ~RefusingTestDevice() {
        no_msaa_scratch = false;
    }
};

/// Software read traps on a Switch 1 title whose reads flush the buffer data. The globals that a
/// rasterizer or the test changes go back at the end.
struct GlobalsGuard {
    GlobalsGuard() {
        Settings::values.use_reactive_flushing.SetValue(true);
        Settings::values.force_reactive_flushing = false;
        Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);
        Tegra::g_nx2_ampere = false;
    }
    ~GlobalsGuard() {
        Settings::values.use_reactive_flushing.SetValue(reactive);
        Settings::values.force_reactive_flushing = force;
        Settings::values.cpu_backend.SetValue(backend);
        Tegra::g_nx2_ampere = ampere;
        Tegra::Nx2ClearGpuWrittenPages();
        FastDraw::g_dynamic_vertex_input = vertex_input;
        FastDraw::g_dynamic_vertex_streams = vertex_streams;
        FastDraw::g_dynamic_state_mask = state_mask;
    }
    const bool reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool force = Settings::values.force_reactive_flushing;
    const Settings::CpuBackend backend = Settings::values.cpu_backend.GetValue();
    const bool ampere = Tegra::g_nx2_ampere.load();
    const bool vertex_input = FastDraw::g_dynamic_vertex_input;
    const bool vertex_streams = FastDraw::g_dynamic_vertex_streams;
    const u8 state_mask = FastDraw::g_dynamic_state_mask;
};

/// The Vulkan rasterizer, with both caches, behind the reads of a guest core. Make it on the heap:
/// its buffer cache alone has a page table of 4 MiB, and the main stack on Windows is 1 MiB.
struct Fixture {
    Fixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        bytes = physical.GetPointerFromRaw<u8>(Base);
        std::memset(bytes, 0, MappedSize);
        for (u64 page = 0; page < MappedSize >> 12; ++page) {
            table.entries.GetAndFault((Base >> 12) + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - Base);
        }
        Guest().SetCurrentPageTable(*process);
        asid = device_memory.RegisterProcess(&Guest());
        rasterizer.emplace(window, gpu, device_memory, *test.device, allocator, tracker, scheduler);
        device_memory.BindInterface(&*rasterizer);
        device_memory.Map(Base, Base, MappedSize, asid);
        InitChannel(channel, memory, true);
        InitChannel(other_channel, other_memory, false);
        rasterizer->BindChannel(channel);
        // As GPU::OnCPURead.
        Guest().SetGpuReadsForTest(&device_memory, [this](DAddr addr, u64 size) {
            ++asked;
            auto area = rasterizer->GetFlushArea(addr, size);
            if (!area.preemtive) {
                const u64 area_size = area.end_address - area.start_address;
                if (!area.in_flight) {
                    rasterizer->FlushRegionForRead(area.start_address, area_size);
                }
                rasterizer->FinishRead(area.start_address, area_size);
                area.preemtive = true;
            }
            return area;
        });
    }

    ~Fixture() {
        scheduler.Finish();
        Guest().SetGpuReadsForTest(nullptr, {});
        for (auto* const state : {&channel, &other_channel}) {
            rasterizer->ReleaseChannel(state->bind_id);
            state->payload.reset();
        }
        memory.reset();
        other_memory.reset();
        device_memory.Unmap(Base, MappedSize);
        rasterizer.reset();
        device_memory.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    void InitChannel(Tegra::Control::ChannelState& state,
                     std::shared_ptr<Tegra::MemoryManager>& gpu_memory, bool native_tiling) {
        gpu_memory =
            std::make_shared<Tegra::MemoryManager>(system, device_memory, 32, 1ULL << 31, 16);
        gpu_memory->BindRasterizer(&*rasterizer);
        if (native_tiling) {
            gpu_memory->EnableNativeTiling();
        }
        gpu_memory->Map(GpuBase, Base, MappedSize, Tegra::PTEKind::PITCH, true);
        state.memory_manager = gpu_memory.get();
        state.Init(system, 0);
        state.BindRasterizer(&*rasterizer);
        rasterizer->InitializeChannel(state);
    }

    Core::Memory::Memory& Guest() {
        return process->GetMemory();
    }

    /// The GPU fills an image: every byte of it is `value` afterwards.
    void ClearImage(DAddr address, u32 width, u32 height, u8 value,
                    MsaaMode samples = MsaaMode::Msaa1x1) {
        auto& maxwell_3d = channel.payload->maxwell_3d;
        auto& regs = maxwell_3d.regs;
        auto& rt = regs.rt[0];
        rt.address_high = 0;
        rt.address_low = static_cast<u32>(address - Base + GpuBase);
        rt.width = width;
        rt.height = height;
        rt.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        rt.tile_mode = {};
        rt.depth.Assign(1);
        rt.array_pitch = width * height;
        regs.anti_alias_samples_mode = samples;
        regs.rt_control = {};
        regs.rt_control.count.Assign(1);
        regs.surface_clip.width.Assign(width);
        regs.surface_clip.height.Assign(height);
        regs.clear_color.fill(static_cast<f32>(value) / 255.0f);
        regs.clear_surface.raw = 0xF << 2;
        maxwell_3d.dirty.flags.set();
        rasterizer->Clear(1);
    }

    /// The GPU writes `value` to the 512 bytes of buffer data. Sets `failed` if it couldn't: a core
    /// thread calls it too, where a failed REQUIRE would end the program.
    void WriteBuffer(u8 value) {
        ClearImage(Source, SourceWidth, SourceHeight, value);
        const Tegra::DMA::ImageCopy copy{.length_x = SourceWidth, .length_y = SourceHeight};
        const Tegra::DMA::ImageOperand source{
            .bytes_per_pixel = 4,
            .params{.block_size{},
                    .width = SourceWidth,
                    .height = SourceHeight,
                    .depth = 1,
                    .layer = 0,
                    .origin{}},
            .address = Source - Base + GpuBase,
        };
        const Tegra::DMA::BufferOperand dest{
            .pitch = SourceWidth * 4,
            .width = SourceWidth,
            .height = SourceHeight,
            .address = BufferData - Base + GpuBase,
        };
        auto& dma = rasterizer->AccessAccelerateDMA();
        // The first copy from an image only marks it for this.
        failed |= !dma.ImageToBuffer(copy, source, dest) && !dma.ImageToBuffer(copy, source, dest);
    }

    void WriteImage(u8 value) {
        ClearImage(Image, ImageWidth, ImageHeight, value);
    }
    void WriteMultisampledImage(u8 value) {
        ClearImage(Image, ImageWidth, ImageHeight, value, MsaaMode::Msaa2x2);
    }

    /// Runs `body` on a thread the kernel counts as core 0, which keeps a read area.
    template <typename Func>
    void OnCore(Func&& body) {
        std::jthread core{[&] {
            system.Kernel().RegisterCoreThread(0);
            body();
        }};
    }

    GlobalsGuard globals;
    ScopedSystemTestContext context;
    RefusingTestDevice test;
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
    /// Without native tiling: while it is bound, reads don't flush the buffer data.
    std::shared_ptr<Tegra::MemoryManager> other_memory;
    Tegra::Control::ChannelState other_channel{1};
    u8* bytes{};
    int asked{};
    bool failed{};
};

} // Anonymous namespace

TEST_CASE("Guest reads of a page with an image and buffer data see each GPU write",
          "[video_core][vulkan][read_traps]") {
    const auto f = std::make_unique<Fixture>();
    auto& guest = f->Guest();
    int first = -1;
    int second = -1;
    int asked = -1;

    SECTION("The image answers, and then the buffer data is written again") {
        f->WriteBuffer(0x11);
        f->WriteImage(0x22);
        f->OnCore([&] {
            first = guest.Read8(Image);
            asked = f->asked;
            f->WriteBuffer(0x33);
            second = guest.Read8(BufferData);
        });
        CHECK(first == 0x22);
        CHECK(asked == 1);
        CHECK(second == 0x33);
    }
    SECTION("The buffer data answers, beside an image that no read flushed") {
        // After its first read, the buffer data is copied back at the fences and not by reads.
        f->WriteBuffer(0x11);
        f->OnCore([&] {
            first = guest.Read8(BufferData);
            f->WriteImage(0x22);
            (void)guest.Read8(BufferData);
            asked = f->asked;
            (void)guest.Read8(BufferData + 4);
            asked = f->asked - asked;
            second = guest.Read8(Image);
        });
        CHECK(first == 0x11);
        CHECK(asked == 0);
        CHECK(second == 0x22);
    }
    SECTION("Neither has GPU writes left, and then the buffer data is written again") {
        f->WriteBuffer(0x11);
        f->rasterizer->FlushRegion(BufferData, 0x200, VideoCommon::CacheType::BufferCache);
        f->OnCore([&] {
            first = guest.Read8(BufferData);
            f->WriteBuffer(0x33);
            second = guest.Read8(BufferData);
        });
        CHECK(first == 0x11);
        CHECK(second == 0x33);
    }
    SECTION("Nothing answers, and then the buffer data is written again") {
        Tegra::g_nx2_ampere = true;
        f->WriteBuffer(0x11);
        f->rasterizer->FlushRegion(BufferData, 0x200, VideoCommon::CacheType::BufferCache);
        f->rasterizer->BindChannel(f->other_channel);
        f->OnCore([&] {
            first = guest.Read8(BufferData);
            f->rasterizer->BindChannel(f->channel);
            f->WriteBuffer(0x33);
            second = guest.Read8(BufferData);
        });
        CHECK(first == 0x11);
        CHECK(second == 0x33);
    }
    SECTION("Nothing answers beside an image that no read flushed, with the other channel bound") {
        f->WriteImage(0x22);
        f->rasterizer->BindChannel(f->other_channel);
        f->OnCore([&] {
            first = guest.Read8(BufferData);
            asked = f->asked;
            (void)guest.Read8(BufferData + 4);
            asked = f->asked - asked;
            second = guest.Read8(Image);
        });
        CHECK(first == 0);
        CHECK(asked == 0);
        CHECK(second == 0x22);
    }
    CHECK_FALSE(f->failed);
}

TEST_CASE("A multisampled image without memory to copy it out doesn't hold a guest read up",
          "[video_core][vulkan][read_traps]") {
    const auto f = std::make_unique<Fixture>();
    auto& guest = f->Guest();
    int before = -1;
    int asked = -1;
    int beside = -1;
    int tries = -1;
    int after = -1;
    f->WriteMultisampledImage(0x22);
    refusals = 0;
    no_msaa_scratch = true;
    f->OnCore([&] {
        // The read ends with the old bytes, and the next ones don't try again.
        before = guest.Read8(Image);
        (void)guest.Read8(Image);
        (void)guest.Read8(Image + 0x1000);
        asked = f->asked;
    });
    CHECK(asked == 1);
    CHECK(before == 0);
    // The allocator asks the driver more than once in each try.
    const int each = refusals;
    REQUIRE(each > 0);

    SECTION("A read beside it brings its trap back, for one more try") {
        f->OnCore([&] {
            f->WriteBuffer(0x33);
            // This flushes the whole page, so it tries the image too.
            beside = guest.Read8(BufferData);
            tries = refusals / each;
            before = guest.Read8(Image);
            (void)guest.Read8(Image);
        });
        CHECK(beside == 0x33);
        CHECK(tries == 2);
        CHECK(before == 0);
        CHECK(refusals == 3 * each);
    }
    SECTION("With memory after a read beside it, the next read sees it") {
        f->OnCore([&] {
            f->WriteBuffer(0x33);
            beside = guest.Read8(BufferData);
            no_msaa_scratch = false;
            after = guest.Read8(Image);
        });
        CHECK(beside == 0x33);
        CHECK(after == 0x22);
    }
    SECTION("With memory again and no other read, it is armed after a while") {
        no_msaa_scratch = false;
        for (int frame = 0; frame < 61; ++frame) {
            f->rasterizer->TickFrame();
        }
        f->OnCore([&] { after = guest.Read8(Image); });
        CHECK(after == 0x22);
    }
    CHECK_FALSE(f->failed);
}
