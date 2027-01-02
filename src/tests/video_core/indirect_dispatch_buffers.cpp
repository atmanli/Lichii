// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/pte_kind.h"

// Last: Vulkan's headers bring X11's macros, which break enumerators in the headers above
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using Tegra::Engines::KeplerCompute;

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

constexpr u32 BufferWords = 1024;
constexpr u32 BufferBytes = BufferWords * sizeof(u32);

constexpr DAddr DeviceBase = 0x10000;
constexpr u32 MappedSize = 0x40000;
constexpr GPUVAddr GpuBase = 0x100000;
constexpr GPUVAddr Storage = GpuBase;
constexpr GPUVAddr Descriptor = GpuBase + 0x28000; ///< The launch description
constexpr GPUVAddr Program = GpuBase + 0x20000;
constexpr GPUVAddr Constants = GpuBase + 0x30000;
constexpr u32 StoragePointer = 0x310; ///< In constant buffer 0, where NVN keeps them

/// Adds one to the word its workgroup's X names in the storage buffer.
constexpr std::array<u64, 12> AddOne{
    0x001f8000fc0007e0ULL,                                       // sched
    0xf0c8000002570002ULL,                                       // S2R R2, SR_CTAID.X
    0x3848000000270202ULL,                                       // SHL R2, R2, 2
    0x4c10800000070200ULL | (u64{StoragePointer / 4} << 20),     // IADD R0.CC, R2, c[0][pointer]
    0x001f8000fc0007e0ULL,                                       // sched
    0x4c1008000007ff01ULL | (u64{StoragePointer / 4 + 1} << 20), // IADD.X R1, RZ, c[0][pointer + 4]
    0xeed4200000070003ULL,                                       // LDG.E R3, [R0]
    0x1c00000000170303ULL,                                       // IADD32I R3, R3, 1
    0x001f8000fc0007e0ULL,                                       // sched
    0xeedc200000070003ULL,                                       // STG.E [R0], R3
    0xe30000000007000fULL,                                       // EXIT
    0xe2400fffff87000fULL,                                       // BRA itself, the program's end
};

/// Puts back what a pipeline cache tells the whole process about its device's dynamic state.
struct ScopedDynamicState {
    ~ScopedDynamicState() {
        VideoCommon::Nx2FastDraw::g_dynamic_vertex_input = vertex_input;
        VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams = vertex_streams;
        VideoCommon::Nx2FastDraw::g_dynamic_state_mask = state_mask;
    }

    const bool vertex_input = VideoCommon::Nx2FastDraw::g_dynamic_vertex_input;
    const bool vertex_streams = VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams;
    const u8 state_mask = VideoCommon::Nx2FastDraw::g_dynamic_state_mask;
};

/// The whole Vulkan rasterizer over guest memory of its own, without a window's surface.
/// Keep it on the heap: the buffer cache's page table alone is larger than Windows' stack.
struct Fixture {
    ScopedDynamicState dynamic_state;
    VideoCore::Tests::VulkanTestDevice vulkan;
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::GPU gpu{system, false, false};
    HeadlessWindow window;
    Vulkan::MemoryAllocator allocator{*vulkan.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*vulkan.device, tracker};
    std::optional<Vulkan::RasterizerVulkan> rasterizer;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    std::shared_ptr<Tegra::MemoryManager> memory;
    Tegra::Control::ChannelState channel{0};
    u8* bytes{};

    Fixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        bytes = physical.GetPointerFromRaw<u8>(DeviceBase);
        std::memset(bytes, 0, MappedSize);
        for (u64 page = 0; page < MappedSize / 0x1000; ++page) {
            table.entries.GetAndFault((DeviceBase >> 12) + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - DeviceBase);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device_memory.RegisterProcess(&process->GetMemory());
        rasterizer.emplace(window, gpu, device_memory, *vulkan.device, allocator, tracker,
                           scheduler);
        device_memory.BindInterface(&*rasterizer);
        device_memory.Map(DeviceBase, DeviceBase, MappedSize, asid);
        memory = std::make_shared<Tegra::MemoryManager>(system, device_memory, 32, 1ULL << 31, 16);
        channel.memory_manager = memory.get();
        channel.Init(system, 0);
        channel.BindRasterizer(&*rasterizer);
        memory->Map(GpuBase, DeviceBase, MappedSize, Tegra::PTEKind::PITCH, true);
        rasterizer->InitializeChannel(channel);
        rasterizer->BindChannel(channel);

        std::memcpy(Bytes(Program), AddOne.data(), sizeof(AddOne));
    }

    ~Fixture() {
        scheduler.Finish();
        rasterizer->ReleaseChannel(channel.bind_id);
        rasterizer.reset();
        device_memory.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    u8* Bytes(GPUVAddr address) {
        return bytes + (address - GpuBase);
    }

    /// Runs AddOne over a storage buffer. With `arguments`, the grid's three words come from there,
    /// as a command list that sends words the GPU wrote. The words sent with it make a grid of
    /// one, so that a dispatch that isn't indirect reaches a single word.
    void Dispatch(GPUVAddr address, std::optional<GPUVAddr> arguments = {}) {
        const std::array<u32, 4> pointer{static_cast<u32>(address), static_cast<u32>(address >> 32),
                                         BufferBytes, 0};
        memory->WriteBlock(Constants + StoragePointer, pointer.data(), sizeof(pointer));
        auto& compute = channel.payload->kepler_compute;
        compute.regs.code_loc.address_high = static_cast<u32>(Program >> 32);
        compute.regs.code_loc.address_low = static_cast<u32>(Program);
        KeplerCompute::LaunchParams launch{};
        launch.grid_dim_x.Assign(BufferWords);
        launch.grid_dim_y.Assign(1);
        launch.grid_dim_z.Assign(1);
        launch.block_dim_x.Assign(1);
        launch.block_dim_y.Assign(1);
        launch.block_dim_z.Assign(1);
        launch.const_buffer_enable_mask.Assign(1);
        launch.const_buffer_config[0].address_low = static_cast<u32>(Constants);
        launch.const_buffer_config[0].address_high.Assign(static_cast<u32>(Constants >> 32));
        launch.const_buffer_config[0].size.Assign(0x1000);
        memory->WriteBlock(Descriptor, &launch, sizeof(launch));
        if (arguments) {
            constexpr GPUVAddr GridAddress =
                Descriptor + offsetof(KeplerCompute::LaunchParams, grid_dim_x);
            // The launch has y and z in the halves of one word
            constexpr std::array<u32, 3> grid{1, 1 | 1 << 16, 0};
            compute.regs.upload.line_length_in = sizeof(grid);
            compute.regs.upload.line_count = 1;
            compute.regs.upload.dest.address_high = static_cast<u32>(GridAddress >> 32);
            compute.regs.upload.dest.address_low = static_cast<u32>(GridAddress);
            // An upload is noted with the source of the one before it, so it is sent twice
            for (u32 time = 0; time < 2; ++time) {
                Call(0x6c, 1); // Upload, linear
                compute.current_dma_segment = *arguments;
                compute.current_dirty = true;
                compute.CallMultiMethod(system, 0x6d, grid.data(), 3, 3);
            }
        }
        compute.regs.launch_desc_loc.address = static_cast<u32>(Descriptor >> 8);
        Call(0xaf, 0); // Launch
    }

    void Call(u32 method, u32 argument) {
        channel.payload->kepler_compute.CallMethod(system, method, argument, true);
    }

    /// What the CPU reads at a GPU address once the GPU is done.
    std::vector<u32> Read(GPUVAddr address) {
        rasterizer->FlushRegion(DeviceBase + (address - GpuBase), BufferBytes,
                                VideoCommon::CacheType::All);
        std::vector<u32> words(BufferWords);
        std::memcpy(words.data(), Bytes(address), BufferBytes);
        return words;
    }
};

size_t Count(const std::vector<u32>& words, u32 value) {
    UNSCOPED_INFO("The first and last words are " << words.front() << " and " << words.back());
    return static_cast<size_t>(std::ranges::count(words, value));
}

} // Anonymous namespace

// Buffers cover whole blocks of 64 KiB
constexpr GPUVAddr BlockEnd = GpuBase + 0x10000;
constexpr std::array<u32, 3> Grid{BufferWords, 1, 1};

TEST_CASE("An indirect dispatch keeps its writes when finding its arguments joins its buffer",
          "[video_core][vulkan][indirect_dispatch_buffers]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // The dispatch writes the first block's buffer. The arguments end in it, run out of it into
    // the next block, or start there. Only the two that cross fail without the fix.
    const GPUVAddr arguments = BlockEnd - GENERATE(12u, 8u, 4u, 0u);
    CAPTURE(arguments);
    f.memory->WriteBlock(arguments, Grid.data(), sizeof(Grid));
    const bool next_block_has_buffer = GENERATE(false, true);
    CAPTURE(next_block_has_buffer);
    f.Dispatch(Storage);
    if (next_block_has_buffer) {
        f.Dispatch(BlockEnd + 0x4000);
    }
    f.Dispatch(Storage, arguments);
    CHECK(Count(f.Read(Storage), 2) == BufferWords);
    f.Dispatch(Storage);
    CHECK(Count(f.Read(Storage), 3) == BufferWords);
}

TEST_CASE("An indirect dispatch finds its arguments when its buffer joins theirs",
          "[video_core][vulkan][indirect_dispatch_buffers]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // The arguments' block is the second of the two that the dispatch writes in. This guards the
    // opposite order, and passes without the fix too.
    constexpr GPUVAddr Across = BlockEnd - BufferBytes / 2;
    constexpr GPUVAddr Arguments = BlockEnd + 0x4000;
    f.memory->WriteBlock(Arguments, Grid.data(), sizeof(Grid));
    f.Dispatch(Storage);
    f.Dispatch(Across, Arguments);
    CHECK(Count(f.Read(Across), 1) == BufferWords);
    f.Dispatch(Across);
    CHECK(Count(f.Read(Across), 2) == BufferWords);
}
