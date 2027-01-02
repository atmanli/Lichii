// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// An upload to a buffer nothing uses goes ahead of the open render pass instead of ending it
// (BufferCacheRuntime::CanReorderUpload). A command has to mark what it reads or writes there, or
// the upload overtakes it.

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "shader_recompiler/program_header.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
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

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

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

constexpr u32 Size = 64;
constexpr u32 ImageWords = Size * Size;
constexpr u32 ImageBytes = ImageWords * sizeof(u32);

// Each in a 64 KiB block of its own, so that they share no buffer
constexpr DAddr DeviceBase = 0x10000;
constexpr GPUVAddr GpuBase = 0x100000;
constexpr GPUVAddr Programs = GpuBase;
constexpr GPUVAddr Vertices = GpuBase + 0x10000;
constexpr GPUVAddr Arguments = GpuBase + 0x20000;
constexpr GPUVAddr DrawCount = GpuBase + 0x30000;
constexpr GPUVAddr Target = GpuBase + 0x40000;
constexpr GPUVAddr OtherTarget = GpuBase + 0x50000;
constexpr GPUVAddr Source = GpuBase + 0x60000;
constexpr GPUVAddr Reports = GpuBase + 0x70000;
constexpr u32 NumReports = 20; ///< 64 KiB apart
constexpr u32 MappedSize = 0x70000 + NumReports * 0x10000;
/// Three times the same vertex: a draw of these opens a render pass and paints nothing.
constexpr GPUVAddr Nothing = Vertices + 0x100;

constexpr u32 Green = 0xFF00FF00;

// A program's first instruction goes on a 32-byte boundary, and its header right before it
constexpr u32 VertexProgram = 0x1000 - sizeof(Shader::ProgramHeader);
constexpr u32 PixelProgram = 0x2000 - sizeof(Shader::ProgramHeader);
constexpr u64 Sched = 0x001F8000FC0007E0;
constexpr u64 Exit = 0xE30000000007000F;

/// The position is the first attribute.
constexpr std::array<u64, 12> VertexCode{
    Sched,
    0xEFD87F800807FF00, // ALD R0, a[0x80]
    0xEFD87F800847FF01, // ALD R1, a[0x84]
    0xEFD87F800887FF02, // ALD R2, a[0x88]
    Sched,
    0xEFD87F8008C7FF03, // ALD R3, a[0x8c]
    0xEFF07F800707FF00, // AST a[0x70], R0
    0xEFF07F800747FF01, // AST a[0x74], R1
    Sched,
    0xEFF07F800787FF02, // AST a[0x78], R2
    0xEFF07F8007C7FF03, // AST a[0x7c], R3
    Exit,
};

/// Every pixel is green.
constexpr std::array<u64, 8> PixelCode{
    Sched,
    0x010000000007F000,                         // MOV32I R0, 0
    0x010000000007F001 | u64{0x3F800000} << 20, // MOV32I R1, 1.0
    0x010000000007F002,                         // MOV32I R2, 0
    Sched,
    0x010000000007F003 | u64{0x3F800000} << 20, // MOV32I R3, 1.0
    Exit,
    Exit,
};

/// A triangle over the whole target
constexpr std::array<f32, 12> Triangle{
    -1.0f, -1.0f, 0.5f, 1.0f, 3.0f, -1.0f, 0.5f, 1.0f, -1.0f, 3.0f, 0.5f, 1.0f,
};

/// Builds pipelines before their first draw goes on, and puts back what a pipeline cache tells
/// the whole process about its device's dynamic state.
struct ScopedState {
    ScopedState() {
        Settings::values.use_asynchronous_shaders.SetValue(false);
        Settings::values.render_thread.SetValue(true);
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    }
    ~ScopedState() {
        Settings::values.use_asynchronous_shaders.SetValue(asynchronous);
        Settings::values.render_thread.SetValue(render_thread);
        Settings::values.renderer_backend.SetValue(backend);
        VideoCommon::Nx2FastDraw::g_dynamic_vertex_input = vertex_input;
        VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams = vertex_streams;
        VideoCommon::Nx2FastDraw::g_dynamic_state_mask = state_mask;
    }

    const bool asynchronous = Settings::values.use_asynchronous_shaders.GetValue();
    const bool render_thread = Settings::values.render_thread.GetValue();
    const Settings::RendererBackend backend = Settings::values.renderer_backend.GetValue();
    const bool vertex_input = VideoCommon::Nx2FastDraw::g_dynamic_vertex_input;
    const bool vertex_streams = VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams;
    const u8 state_mask = VideoCommon::Nx2FastDraw::g_dynamic_state_mask;
};

/// The whole Vulkan rasterizer over guest memory of its own, without a window's surface.
/// Keep it on the heap: the buffer cache's page table alone is larger than Windows' stack.
struct Fixture {
    ScopedState state;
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

        Shader::ProgramHeader header{};
        header.common0.sph_type.Assign(1);
        header.common0.shader_type.Assign(1);
        std::memcpy(Bytes(Programs + VertexProgram), &header, sizeof(header));
        std::memcpy(Bytes(Programs + VertexProgram) + sizeof(header), VertexCode.data(),
                    sizeof(VertexCode));
        header = {};
        header.common0.sph_type.Assign(2);
        header.common0.shader_type.Assign(5);
        header.ps.omap.target = 0xF;
        std::memcpy(Bytes(Programs + PixelProgram), &header, sizeof(header));
        std::memcpy(Bytes(Programs + PixelProgram) + sizeof(header), PixelCode.data(),
                    sizeof(PixelCode));
        std::memcpy(Bytes(Vertices), Triangle.data(), sizeof(Triangle));
        for (size_t vertex = 0; vertex < 3; ++vertex) {
            std::memcpy(Bytes(Nothing) + vertex * 4 * sizeof(f32), Triangle.data(),
                        4 * sizeof(f32));
        }

        auto& regs = Engine().regs;
        regs.program_region.address_low = static_cast<u32>(Programs);
        regs.pipelines[1].enable.Assign(1);
        regs.pipelines[1].program.Assign(Maxwell::ShaderType::VertexB);
        regs.pipelines[1].offset = VertexProgram;
        regs.pipelines[5].enable.Assign(1);
        regs.pipelines[5].program.Assign(Maxwell::ShaderType::Pixel);
        regs.pipelines[5].offset = PixelProgram;
        auto& attribute = regs.vertex_attrib_format[0];
        attribute.constant.Assign(0);
        attribute.size.Assign(Maxwell::VertexAttribute::Size::Size_R32_G32_B32_A32);
        attribute.type.Assign(Maxwell::VertexAttribute::Type::Float);
        regs.surface_clip.width.Assign(Size);
        regs.surface_clip.height.Assign(Size);
        regs.viewport_scale_offset_enabled = 1;
        auto& viewport = regs.viewport_transform[0];
        viewport.scale_x = viewport.scale_y = viewport.translate_x = viewport.translate_y =
            Size / 2.0f;
        viewport.scale_z = 1.0f;
        regs.rt_control.count.Assign(1);
        regs.rt[0].width = regs.rt[0].height = Size;
        regs.rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        regs.rt[0].depth.Assign(1);
    }

    ~Fixture() {
        scheduler.Finish();
        rasterizer->ReleaseChannel(channel.bind_id);
        rasterizer.reset();
        device_memory.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    Tegra::Engines::Maxwell3D& Engine() {
        return channel.payload->maxwell_3d;
    }
    u8* Bytes(GPUVAddr address) {
        return bytes + (address - GpuBase);
    }

    /// A draw to `target`, of vertices at `vertices`
    void Setup(GPUVAddr target, GPUVAddr vertices = Vertices, u32 size = sizeof(Triangle)) {
        auto& regs = Engine().regs;
        regs.rt[0].address_low = static_cast<u32>(target);
        regs.vertex_streams[0].stride.Assign(4 * sizeof(f32));
        regs.vertex_streams[0].enable.Assign(1);
        regs.vertex_streams[0].address_low = static_cast<u32>(vertices);
        regs.vertex_stream_limits[0].address_low = static_cast<u32>(vertices) + size - 1;
        auto& draw = Engine().draw_manager.draw_state;
        draw.topology = Maxwell::PrimitiveTopology::Triangles;
        draw.vertex_buffer = {.first = 0, .count = 3};
        draw.instance_count = 1;
        // Written here and not by the engine's methods
        Engine().dirty.flags.set();
    }
    /// The open render pass, which draws to `target` but has painted nothing yet
    u64 OpenPass(GPUVAddr target) {
        Draw(target, Nothing);
        REQUIRE(scheduler.IsRenderPassActive());
        return scheduler.RenderPassSerial();
    }
    void Draw(GPUVAddr target, GPUVAddr vertices = Vertices, u32 size = sizeof(Triangle)) {
        Setup(target, vertices, size);
        rasterizer->Draw(false, 1);
    }

    /// Writes words from the CPU.
    void Write(GPUVAddr address, std::span<const u32> words) {
        memory->WriteBlock(address, words.data(), words.size_bytes());
    }
    void Fill(GPUVAddr address, u32 value) {
        Write(address, std::vector<u32>(ImageWords, value));
    }

    /// Everything before this is done, and the caches know it.
    void NextBatch() {
        rasterizer->TickFrame();
        scheduler.Finish();
    }

    /// How many words of an image are `value` once the GPU is done
    size_t Count(GPUVAddr image, u32 value) {
        rasterizer->FlushRegion(DeviceBase + (image - GpuBase), ImageBytes,
                                VideoCommon::CacheType::All);
        std::vector<u32> words(ImageWords);
        std::memcpy(words.data(), Bytes(image), ImageBytes);
        UNSCOPED_INFO("The first word is " << words.front());
        return static_cast<size_t>(std::ranges::count(words, value));
    }
};

enum class Kind {
    FromArguments,
    FromCount,
    FromByteCount,
};

/// An indirect draw of the triangle, or of nothing, by what the GPU finds in one word.
struct IndirectDraw {
    Fixture& f;
    const Kind kind;

    void WriteWord(bool draws) {
        const u32 value = !draws                        ? 0
                          : kind == Kind::FromCount     ? 1
                          : kind == Kind::FromArguments ? 3
                                                        : 48;
        f.Write(kind == Kind::FromCount ? DrawCount : Arguments, std::array{value});
    }
    void Prepare() {
        f.Write(Arguments, std::array<u32, 4>{3, 1, 0, 0});
        WriteWord(true);
    }
    void Draw(GPUVAddr target) {
        f.Setup(target);
        f.Engine().draw_manager.indirect_state = {
            .is_byte_count = kind == Kind::FromByteCount,
            .is_indexed = false,
            .include_count = kind == Kind::FromCount,
            .count_start_address = DrawCount,
            .indirect_start_address = Arguments,
            .buffer_size = kind == Kind::FromByteCount ? 4U : 16U,
            .max_draw_counts = 1,
            .stride = 16,
        };
        f.rasterizer->DrawIndirect();
    }
};

} // Anonymous namespace

TEST_CASE("What an indirect draw reads is not overtaken by a later write of it",
          "[video_core][vulkan][upload_order]") {
    const Kind kind = GENERATE(Kind::FromArguments, Kind::FromCount, Kind::FromByteCount);
    const bool reads = GENERATE(true, false);
    CAPTURE(static_cast<int>(kind), reads);
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (kind == Kind::FromByteCount && !f.vulkan.device->IsTransformFeedbackDrawSupported()) {
        SKIP("The device draws no byte counts");
    }
    if (kind == Kind::FromCount && !f.vulkan.device->IsKhrDrawIndirectCountSupported()) {
        SKIP("The device draws no counts");
    }
    IndirectDraw draw{f, kind};

    // The word reaches the buffer in a batch of its own.
    draw.Prepare();
    draw.WriteWord(reads);
    draw.Draw(Target);
    REQUIRE(f.Count(Target, Green) == (reads ? ImageWords : 0));
    f.Fill(Target, 0);
    f.NextBatch();

    // Only the indirect draw paints, and only with the word it should find.
    const u64 pass = f.OpenPass(Target);
    if (reads) {
        draw.Draw(Target);
        REQUIRE(f.scheduler.RenderPassSerial() == pass);
    }
    draw.WriteWord(!reads);
    draw.Draw(Target);
    const bool same_pass = f.scheduler.RenderPassSerial() == pass;
    INFO("The upload left the pass open: " << same_pass);
    if (!reads) {
        CHECK(same_pass);
    }
    CHECK(f.Count(Target, Green) == ImageWords);
}

TEST_CASE("An upload elsewhere in the buffer an indirect draw reads leaves the render pass open",
          "[video_core][vulkan][upload_order]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (!f.scheduler.BufferArenaEnabled()) {
        SKIP("The buffer arena is off in the environment or for this driver");
    }
    IndirectDraw draw{f, Kind::FromArguments};
    constexpr GPUVAddr Elsewhere = Arguments + 0x4000;
    bool pass_open = false;
    bool same_pass = false;
    // The buffers' clock only moves with each command on the GPU thread.
    std::thread{[&] {
        VideoCommon::GpuSplit::MarkGpuThread();
        // One buffer for both, which a batch of its own fills
        f.Draw(Target, Arguments, 0x5000);
        draw.Prepare();
        draw.Draw(Target);
        f.memory->WriteBlock(Elsewhere, Triangle.data(), sizeof(Triangle));
        f.Draw(Target, Elsewhere);
        f.NextBatch();

        // By the time of the indirect draw, the last upload to the buffer is long ago.
        for (int i = 0; i < 100; ++i) {
            f.Draw(Target);
        }
        draw.Draw(Target);
        pass_open = f.scheduler.IsRenderPassActive();
        const u64 pass = f.scheduler.RenderPassSerial();
        f.memory->WriteBlock(Elsewhere, Triangle.data(), sizeof(Triangle));
        f.Draw(Target, Elsewhere);
        same_pass = f.scheduler.RenderPassSerial() == pass;
    }}.join();
    REQUIRE(pass_open);
    CHECK(same_pass);
}

TEST_CASE("What a DMA copy to an image reads is not overtaken by a later write of it",
          "[video_core][vulkan][upload_order]") {
    const bool reads = GENERATE(true, false);
    CAPTURE(reads);
    constexpr u32 Old = 0x11223344;
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    const auto copy = [&] {
        Tegra::DMA::ImageOperand image{.bytes_per_pixel = 4,
                                       .params = {.block_size = {},
                                                  .width = Size,
                                                  .height = Size,
                                                  .depth = 1,
                                                  .layer = 0,
                                                  .origin = {}},
                                       .address = Target};
        const Tegra::DMA::BufferOperand buffer{
            .pitch = Size * 4, .width = Size, .height = Size, .address = Source};
        return f.rasterizer->AccessAccelerateDMA().BufferToImage(
            {.length_x = Size, .length_y = Size}, buffer, image);
    };

    // The source reaches the buffer in a batch of its own.
    f.Draw(Target);
    f.Fill(Source, Old);
    REQUIRE(copy());
    f.NextBatch();
    f.Draw(Target);

    if (reads) {
        REQUIRE(copy());
    }
    const u64 pass = f.OpenPass(OtherTarget);
    // The same bytes are vertices too: the old ones paint nothing, and a draw needs the new ones.
    std::vector<u32> words(ImageWords);
    std::memcpy(words.data(), Triangle.data(), sizeof(Triangle));
    f.Write(Source, words);
    f.Draw(OtherTarget, Source, ImageBytes);
    const bool same_pass = f.scheduler.RenderPassSerial() == pass;
    INFO("The upload left the pass open: " << same_pass);
    if (reads) {
        CHECK(f.Count(Target, Old) == ImageWords);
    } else {
        CHECK(same_pass);
    }
    CHECK(f.Count(OtherTarget, Green) == ImageWords);
}

TEST_CASE("A report is not written over a later write of its place",
          "[video_core][vulkan][upload_order]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (!f.vulkan.device->IsKhrDrawIndirectCountSupported()) {
        SKIP("The device draws no counts");
    }
    IndirectDraw draw{f, Kind::FromCount};
    draw.Prepare();
    draw.Draw(Target);
    REQUIRE(f.Count(Target, Green) == ImageWords);

    // Each round syncs the count and a report in a new buffer, which comes second. Once in a while
    // it makes the cache move all its buffers.
    for (u32 round = 0; round < NumReports; ++round) {
        CAPTURE(round);
        const GPUVAddr report = Reports + round * 0x10000;
        f.Fill(Target, 0);
        f.NextBatch();
        for (const GPUVAddr address : {DrawCount, report}) {
            f.rasterizer->Query(address, VideoCommon::QueryType::Payload,
                                VideoCommon::QueryPropertiesFlags{}, 0, 0);
        }
        f.rasterizer->WaitForIdle();
        f.OpenPass(Target);
        draw.WriteWord(true);
        draw.Draw(Target);
        CHECK(f.Count(Target, Green) == ImageWords);
    }
}
