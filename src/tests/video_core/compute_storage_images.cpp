// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/pte_kind.h"
#include "video_core/texture_cache/samples_helper.h"

// Last: Vulkan's headers bring X11's macros, which break enumerators in the headers above
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace VideoCommon {

struct RasterizerTestAccess {
    static Vulkan::BufferCache& Buffers(Vulkan::RasterizerVulkan& rasterizer) {
        return rasterizer.buffer_cache;
    }
    static Vulkan::PipelineCache& Pipelines(Vulkan::RasterizerVulkan& rasterizer) {
        return rasterizer.pipeline_cache;
    }
    static auto& ReadDownloads(Vulkan::BufferCache& buffer_cache) {
        return buffer_cache.read_downloads;
    }
    static u64& EarlyBytes(Vulkan::BufferCache& buffer_cache) {
        return buffer_cache.early_bytes_this_frame;
    }
    static u32& DescriptorEntries(Vulkan::ComputePipeline& pipeline) {
        return pipeline.num_descriptor_entries;
    }
    static std::optional<GPUVAddr>& IndirectAddress(Tegra::Engines::KeplerCompute& compute) {
        return compute.indirect_compute;
    }
    static std::optional<u32>& ListSlot(Tegra::Engines::KeplerCompute& compute) {
        return compute.indirect_list_slot;
    }
};

} // namespace VideoCommon

namespace {

using Tegra::Engines::Fermi2D;
using Tegra::Engines::MaxwellDMA;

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

constexpr u32 ImageWidth = 64;
constexpr u32 ImageHeight = 16;
constexpr u32 ImagePitch = ImageWidth * sizeof(u32);
constexpr u32 ImageWords = ImageWidth * ImageHeight;
constexpr u32 ImageBytes = ImageWords * sizeof(u32);

constexpr DAddr DeviceBase = 0x10000;
constexpr u32 MappedSize = 0x40000;
constexpr GPUVAddr GpuBase = 0x100000;
constexpr GPUVAddr Storage = GpuBase;          ///< The storage buffer and the image over it
constexpr GPUVAddr Lines = GpuBase + 0x8000;   ///< An image that is copied to the split pages
constexpr GPUVAddr Copies = GpuBase + 0x10000; ///< Where the blits put the image
constexpr GPUVAddr Other = GpuBase + 0x18000;  ///< Another storage buffer or image
constexpr GPUVAddr Program = GpuBase + 0x20000;
constexpr GPUVAddr Constants = GpuBase + 0x30000;
constexpr GPUVAddr VertexProgram = Program + 0x1030; ///< Its code is aligned, not its header
constexpr GPUVAddr SplitPages = GpuBase + 0x100000;  ///< See Fixture::MapSplit
constexpr GPUVAddr Between = Other + 0x1800;         ///< Starts between the split pages
constexpr u32 StoragePointer = 0x310; ///< In constant buffer 0, where NVN keeps them

using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
constexpr u32 WaitForIdle = 0x44; ///< The 3D engine's method

/// What writes to the split pages (Fixture::TryWriteSplit)
enum class SplitWrite { Draw, ImageCopy };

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

/// A vertex program: adds one to the word its vertex's index names in the storage buffer, and
/// outputs 9 as the x of the first generic output.
constexpr std::array<u64, 26> AddOnePerVertex{
    0x0000000000000461ULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, // The header
    0x001f8000fc0007e0ULL,                                       // sched
    0xefd87f802fc7ff02ULL,                                       // ALD.B32 R2, a[vertex index]
    0x3848000000270202ULL,                                       // SHL R2, R2, 2
    0x4c10800000070200ULL | (u64{StoragePointer / 4} << 20),     // IADD R0.CC, R2, c[0][pointer]
    0x001f8000fc0007e0ULL,                                       // sched
    0x4c1008000007ff01ULL | (u64{StoragePointer / 4 + 1} << 20), // IADD.X R1, RZ, c[0][pointer + 4]
    0xeed4200000070003ULL,                                       // LDG.E R3, [R0]
    0x1c00000000170303ULL,                                       // IADD32I R3, R3, 1
    0x001f8000fc0007e0ULL,                                       // sched
    0xeedc200000070003ULL,                                       // STG.E [R0], R3
    0x010411000007f004ULL,                                       // MOV32I R4, 9.0
    0xeff07f800807ff04ULL,                                       // AST.B32 a[generic 0.x], R4
    0x001f8000fc0007e0ULL,                                       // sched
    0xe30000000007000fULL,                                       // EXIT
    0xe2400fffff87000fULL,                                       // BRA itself, the program's end
    0,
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

/// The resolution scale for the caches made while it lives.
struct ScopedResolution {
    explicit ScopedResolution(Settings::ResolutionSetup setup) {
        Settings::values.resolution_setup.SetValue(setup);
        Settings::values.UpdateRescalingInfo(0);
    }
    ~ScopedResolution() {
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    }

    const Settings::ResolutionSetup previous = Settings::values.resolution_setup.GetValue();
};

/// Whether the GPU's own writes skip the buffer cache, while it lives
struct ScopedSkipInvalidation {
    explicit ScopedSkipInvalidation(bool skip) {
        Settings::values.skip_cpu_inner_invalidation.SetValue(skip);
    }
    ~ScopedSkipInvalidation() {
        Settings::values.skip_cpu_inner_invalidation.SetValue(previous);
    }

    const bool previous = Settings::values.skip_cpu_inner_invalidation.GetValue();
};

/// Sets whether the pipeline caches made while it lives build synchronously or asynchronously.
struct ScopedSynchronousPipelines {
    explicit ScopedSynchronousPipelines(bool synchronous = true) {
        Settings::values.use_asynchronous_shaders.SetValue(!synchronous);
    }
    ~ScopedSynchronousPipelines() {
        Settings::values.use_asynchronous_shaders.SetValue(previous);
    }

    const bool previous = Settings::values.use_asynchronous_shaders.GetValue();
};

/// Has a rasterizer made while it lives hand its host work to a render thread, once the split runs.
struct ScopedRenderThread {
    ScopedRenderThread() {
        Settings::values.render_thread.SetValue(true);
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    }
    ~ScopedRenderThread() {
        Settings::values.render_thread.SetValue(render_thread);
        Settings::values.renderer_backend.SetValue(backend);
        Tegra::g_nx2_ampere.store(ampere);
        Tegra::Nx2ClearGpuWrittenPages();
    }

    const bool render_thread = Settings::values.render_thread.GetValue();
    const Settings::RendererBackend backend = Settings::values.renderer_backend.GetValue();
    const bool ampere = Tegra::g_nx2_ampere.load();
};

/// A command that reads or writes, or one of the memory barriers around them
struct WatchedCommand {
    enum class Kind { Draw, DrawIndexed, Dispatch, CopyToImage, Barrier };
    Kind kind;
    VkPipelineStageFlags2 src_stages{};
    VkAccessFlags2 src_access{};
    VkPipelineStageFlags2 dst_stages{};
    VkAccessFlags2 dst_access{};
};

/// Watches the commands a device records: Vulkan takes no dispatch inside a render pass.
class CommandWatch {
public:
    explicit CommandWatch(Vulkan::Device& device)
        : dispatch{const_cast<Vulkan::vk::DeviceDispatch&>(device.GetDispatchLoader())} {
        original = dispatch;
        in_pass.clear();
        pass_widths.clear();
        commands.clear();
        dispatches = 0;
        dispatches_in_pass = 0;
        dispatch.vkCmdBeginRenderPass = [](VkCommandBuffer cmdbuf,
                                           const VkRenderPassBeginInfo* begin,
                                           VkSubpassContents contents) {
            {
                std::scoped_lock lock{mutex};
                in_pass[cmdbuf] = true;
                pass_widths.push_back(begin->renderArea.extent.width);
            }
            original.vkCmdBeginRenderPass(cmdbuf, begin, contents);
        };
        dispatch.vkCmdEndRenderPass = [](VkCommandBuffer cmdbuf) {
            {
                std::scoped_lock lock{mutex};
                in_pass[cmdbuf] = false;
            }
            original.vkCmdEndRenderPass(cmdbuf);
        };
        dispatch.vkCmdDispatch = [](VkCommandBuffer cmdbuf, u32 x, u32 y, u32 z) {
            {
                std::scoped_lock lock{mutex};
                ++dispatches;
                dispatches_in_pass += in_pass[cmdbuf] ? 1 : 0;
            }
            Note({.kind = WatchedCommand::Kind::Dispatch});
            original.vkCmdDispatch(cmdbuf, x, y, z);
        };
        dispatch.vkCmdDraw = [](VkCommandBuffer cmdbuf, u32 vertices, u32 instances,
                                u32 first_vertex, u32 first_instance) {
            Note({.kind = WatchedCommand::Kind::Draw});
            original.vkCmdDraw(cmdbuf, vertices, instances, first_vertex, first_instance);
        };
        dispatch.vkCmdDrawIndexed = [](VkCommandBuffer cmdbuf, u32 indices, u32 instances,
                                       u32 first_index, s32 vertex_offset, u32 first_instance) {
            Note({.kind = WatchedCommand::Kind::DrawIndexed});
            original.vkCmdDrawIndexed(cmdbuf, indices, instances, first_index, vertex_offset,
                                      first_instance);
        };
        dispatch.vkCmdCopyBufferToImage = [](VkCommandBuffer cmdbuf, VkBuffer buffer, VkImage image,
                                             VkImageLayout image_layout, u32 num_regions,
                                             const VkBufferImageCopy* regions) {
            Note({.kind = WatchedCommand::Kind::CopyToImage});
            original.vkCmdCopyBufferToImage(cmdbuf, buffer, image, image_layout, num_regions,
                                            regions);
        };
        dispatch.vkCmdPipelineBarrier = [](VkCommandBuffer cmdbuf, VkPipelineStageFlags src,
                                           VkPipelineStageFlags dst, VkDependencyFlags flags,
                                           u32 num_memory, const VkMemoryBarrier* memory,
                                           u32 num_buffers, const VkBufferMemoryBarrier* buffers,
                                           u32 num_images, const VkImageMemoryBarrier* images) {
            for (u32 index = 0; index < num_memory; ++index) {
                Note({WatchedCommand::Kind::Barrier, src, memory[index].srcAccessMask, dst,
                      memory[index].dstAccessMask});
            }
            original.vkCmdPipelineBarrier(cmdbuf, src, dst, flags, num_memory, memory, num_buffers,
                                          buffers, num_images, images);
        };
        if (original.vkCmdPipelineBarrier2) {
            dispatch.vkCmdPipelineBarrier2 = [](VkCommandBuffer cmdbuf,
                                                const VkDependencyInfo* info) {
                for (u32 index = 0; index < info->memoryBarrierCount; ++index) {
                    const VkMemoryBarrier2& barrier = info->pMemoryBarriers[index];
                    Note({WatchedCommand::Kind::Barrier, barrier.srcStageMask,
                          barrier.srcAccessMask, barrier.dstStageMask, barrier.dstAccessMask});
                }
                original.vkCmdPipelineBarrier2(cmdbuf, info);
            };
        }
    }
    ~CommandWatch() {
        dispatch = original;
    }

    static inline std::mutex mutex;
    static inline std::map<VkCommandBuffer, bool> in_pass;
    static inline std::vector<u32> pass_widths;
    static inline u32 dispatches{};
    static inline u32 dispatches_in_pass{};
    static inline std::vector<WatchedCommand> commands; ///< In the order they were recorded

    /// Call with nothing being recorded.
    static void Forget() {
        std::scoped_lock lock{mutex};
        pass_widths.clear();
        commands.clear();
    }

private:
    static void Note(const WatchedCommand& command) {
        std::scoped_lock lock{mutex};
        commands.push_back(command);
    }

    static inline Vulkan::vk::DeviceDispatch original;
    Vulkan::vk::DeviceDispatch& dispatch;
};

/// The whole Vulkan rasterizer over guest memory of its own, without a window's surface.
/// Keep it on the heap: the buffer cache's page table alone is larger than Windows' stack.
struct Fixture {
    ScopedDynamicState dynamic_state;
    ScopedResolution resolution;
    ScopedSynchronousPipelines synchronous_pipelines;
    VideoCore::Tests::VulkanTestDevice vulkan;
    CommandWatch watch{*vulkan.device};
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
    Fermi2D::MemoryLayout layout = Fermi2D::MemoryLayout::Pitch; ///< Of the images blits make
    Tegra::RenderTargetFormat format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM; ///< Of them too

    explicit Fixture(Settings::ResolutionSetup setup = Settings::ResolutionSetup::Res1X,
                     bool async_shaders = false)
        : resolution{setup}, synchronous_pipelines{!async_shaders} {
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
        std::memcpy(Bytes(VertexProgram), AddOnePerVertex.data(), sizeof(AddOnePerVertex));
        auto& regs = channel.payload->maxwell_3d.regs;
        regs.tex_header.address_low = GpuBase + 0x3f000;
        regs.tex_header.limit = 0;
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

    /// Copies one image to another with the 2D engine, which makes the images there are none of.
    void Blit(GPUVAddr source, GPUVAddr destination) {
        REQUIRE(TryBlit(source, destination));
    }

    /// The same, for other threads: a failed REQUIRE there ends the process.
    [[nodiscard]] bool TryBlit(GPUVAddr source, GPUVAddr destination) {
        const auto surface = [this](GPUVAddr address) {
            Fermi2D::Surface result{};
            result.format = format;
            result.linear = layout;
            result.depth = 1;
            result.pitch = ImagePitch;
            result.width = ImageWidth;
            result.height = ImageHeight;
            result.addr_upper = static_cast<u32>(address >> 32);
            result.addr_lower = static_cast<u32>(address);
            return result;
        };
        const Fermi2D::Config config{
            .operation = Fermi2D::Operation::SrcCopy,
            .filter = Fermi2D::Filter::Point,
            .must_accelerate = true,
            .dst_x0 = 0,
            .dst_y0 = 0,
            .dst_x1 = static_cast<s32>(ImageWidth),
            .dst_y1 = static_cast<s32>(ImageHeight),
            .src_x0 = 0,
            .src_y0 = 0,
            .src_x1 = static_cast<s32>(ImageWidth),
            .src_y1 = static_cast<s32>(ImageHeight),
        };
        return rasterizer->AccelerateSurfaceCopy(surface(source), surface(destination), config);
    }

    /// Clears a depth target over the storage buffer. Its size is in samples.
    void ClearDepth(float depth, u32 width = ImageWidth, u32 height = ImageHeight,
                    Tegra::Texture::MsaaMode mode = Tegra::Texture::MsaaMode::Msaa1x1) {
        const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(VideoCommon::NumSamples(mode));
        auto& regs = channel.payload->maxwell_3d.regs;
        regs.zeta.address_high = static_cast<u32>(Storage >> 32);
        regs.zeta.address_low = static_cast<u32>(Storage);
        regs.zeta.format = Tegra::DepthFormat::Z32_FLOAT;
        regs.zeta.array_pitch = ImageBytes / sizeof(u32);
        regs.zeta_size.width = width;
        regs.zeta_size.height = height;
        regs.zeta_size.depth.Assign(1);
        regs.zeta_enable = 1;
        regs.anti_alias_samples_mode = mode;
        regs.surface_clip.width.Assign(width >> samples_x);
        regs.surface_clip.height.Assign(height >> samples_y);
        regs.clear_depth = depth;
        regs.clear_surface.raw = 0;
        regs.clear_surface.Z.Assign(1);
        channel.payload->maxwell_3d.dirty.flags.set();
        rasterizer->Clear(1);
    }

    /// Clears a colour target to zero.
    void ClearColour(GPUVAddr address) {
        auto& regs = channel.payload->maxwell_3d.regs;
        auto& target = regs.rt[0];
        target.address_high = static_cast<u32>(address >> 32);
        target.address_low = static_cast<u32>(address);
        target.width = ImageWidth;
        target.height = ImageHeight;
        target.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        target.tile_mode.block_height.Assign(1); // Two GOBs: the whole image
        target.depth.Assign(1);
        target.array_pitch = ImageBytes / sizeof(u32);
        regs.rt_control.count.Assign(1);
        regs.surface_clip.width.Assign(ImageWidth);
        regs.surface_clip.height.Assign(ImageHeight);
        regs.clear_color = {};
        regs.clear_surface.raw = 0;
        regs.clear_surface.R.Assign(1);
        regs.clear_surface.G.Assign(1);
        regs.clear_surface.B.Assign(1);
        regs.clear_surface.A.Assign(1);
        channel.payload->maxwell_3d.dirty.flags.set();
        rasterizer->Clear(1);
    }

    void SetStorage(GPUVAddr address, u32 words) {
        const std::array<u32, 4> pointer{static_cast<u32>(address), static_cast<u32>(address >> 32),
                                         static_cast<u32>(words * sizeof(u32)), 0};
        memory->WriteBlock(Constants + StoragePointer, pointer.data(), sizeof(pointer));
    }

    /// Draws a point for each of `words` words of a storage buffer, with AddOnePerVertex and
    /// without a rasterizer.
    void Draw(GPUVAddr address, u32 words) {
        SetDraw(address, words);
        auto& maxwell = channel.payload->maxwell_3d;
        maxwell.draw_manager.DrawArray(maxwell, Topology::Points, 0, words, 0, 1);
    }

    /// Sets what Draw draws with, for draws that change some of it.
    void SetDraw(GPUVAddr address, u32 words) {
        SetStorage(address, words);
        auto& maxwell = channel.payload->maxwell_3d;
        auto& regs = maxwell.regs;
        regs.program_region.address_high = static_cast<u32>(Program >> 32);
        regs.program_region.address_low = static_cast<u32>(Program);
        using Regs = Tegra::Engines::Maxwell3D::Regs;
        auto& program = regs.pipelines[static_cast<size_t>(Regs::ShaderType::VertexB)];
        program.enable.Assign(1);
        program.program.Assign(Regs::ShaderType::VertexB);
        program.offset = static_cast<u32>(VertexProgram - Program);
        regs.rasterize_enable = 0;
        maxwell.state.shader_stages[0].const_buffers[0] = {
            .address = Constants, .size = 0x1000, .enabled = true};
        maxwell.dirty.flags.set();
    }

    /// Has draws capture the first generic output's x with transform feedback.
    void StartCapture(GPUVAddr address, u32 size) {
        auto& regs = channel.payload->maxwell_3d.regs;
        regs.transform_feedback_enabled = 1;
        auto& target = regs.transform_feedback.buffers[0];
        target.enable = 1;
        target.address_high = static_cast<u32>(address >> 32);
        target.address_low = static_cast<u32>(address);
        target.size = size;
        regs.transform_feedback.controls[0].varying_count.Assign(1);
        regs.transform_feedback.controls[0].stride = sizeof(u32);
        regs.stream_out_layout[0][0].attribute0.Assign(0x80 / sizeof(u32));
    }

    void StopCapture() {
        channel.payload->maxwell_3d.regs.transform_feedback_enabled = 0;
    }

    /// Runs AddOne over a storage buffer of `words` words.
    void Dispatch(GPUVAddr address = Storage, u32 words = ImageWords) {
        SetStorage(address, words);
        LaunchCompute(words);
    }

    /// Dispatches over what SetStorage set.
    void LaunchCompute(u32 words = ImageWords) {
        auto& compute = channel.payload->kepler_compute;
        compute.regs.code_loc.address_high = static_cast<u32>(Program >> 32);
        compute.regs.code_loc.address_low = static_cast<u32>(Program);
        auto& launch = compute.launch_description;
        launch.program_start = 0;
        launch.grid_dim_x.Assign(words);
        launch.grid_dim_y.Assign(1);
        launch.grid_dim_z.Assign(1);
        launch.block_dim_x.Assign(1);
        launch.block_dim_y.Assign(1);
        launch.block_dim_z.Assign(1);
        launch.const_buffer_enable_mask.Assign(1);
        launch.const_buffer_config[0].address_low = static_cast<u32>(Constants);
        launch.const_buffer_config[0].address_high.Assign(static_cast<u32>(Constants >> 32));
        launch.const_buffer_config[0].size.Assign(0x1000);
        rasterizer->DispatchCompute();
    }

    /// Fills a buffer as the copy engine does for a remapped constant.
    void Fill(u32 value, GPUVAddr address = Storage, u32 words = ImageWords) {
        SetDma(0x408, static_cast<u32>(address >> 32));
        SetDma(0x40c, static_cast<u32>(address));
        SetDma(0x418, words);
        SetDma(0x700, value);
        SetDma(0x708, 4U | (3U << 16)); // X is constant A, four bytes
        LaunchDma(1U << 10);            // Remap
    }

    /// Copies one buffer to another as the copy engine does, in one line.
    void Copy(GPUVAddr source, GPUVAddr destination, u32 size = ImageBytes) {
        SetDma(0x400, static_cast<u32>(source >> 32));
        SetDma(0x404, static_cast<u32>(source));
        SetDma(0x408, static_cast<u32>(destination >> 32));
        SetDma(0x40c, static_cast<u32>(destination));
        SetDma(0x418, size);
        LaunchDma(0);
    }

    /// Copies a block linear image to lines `pitch` bytes apart.
    void CopyToLines(GPUVAddr source, GPUVAddr destination, u32 pitch) {
        SetDma(0x400, static_cast<u32>(source >> 32));
        SetDma(0x404, static_cast<u32>(source));
        SetDma(0x408, static_cast<u32>(destination >> 32));
        SetDma(0x40c, static_cast<u32>(destination));
        SetDma(0x414, pitch);
        SetDma(0x418, ImagePitch);
        SetDma(0x728, 0); // Blocks of one GOB
        SetDma(0x72c, ImagePitch);
        SetDma(0x730, ImageHeight);
        SetDma(0x734, 1);
        LaunchDma((1U << 8) | (1U << 9), ImageHeight); // To pitch, more than one line
    }

    /// Copies lines ImagePitch bytes apart to a block linear image.
    void CopyFromLines(GPUVAddr source, GPUVAddr destination) {
        SetDma(0x400, static_cast<u32>(source >> 32));
        SetDma(0x404, static_cast<u32>(source));
        SetDma(0x408, static_cast<u32>(destination >> 32));
        SetDma(0x40c, static_cast<u32>(destination));
        SetDma(0x410, ImagePitch);
        SetDma(0x418, ImagePitch);
        SetDma(0x70c, 0); // Blocks of one GOB
        SetDma(0x710, ImagePitch);
        SetDma(0x714, ImageHeight);
        SetDma(0x718, 1);
        LaunchDma((1U << 7) | (1U << 9), ImageHeight); // From pitch, more than one line
    }

    /// Two pages that follow each other to the GPU, with another between them in device memory
    void MapSplit() {
        constexpr DAddr First = DeviceBase + (Other - GpuBase);
        memory->Map(SplitPages, First, 0x1000, Tegra::PTEKind::PITCH, false);
        memory->Map(SplitPages + 0x1000, First + 0x4000, 0x1000, Tegra::PTEKind::PITCH, false);
    }

    /// Writes to the split pages with the GPU. A DMA copy from an image always goes on past the
    /// first page instead of to the second one's place. A draw does where storage buffers don't
    /// bind sparse memory (DrawStrays).
    [[nodiscard]] bool TryWriteSplit(SplitWrite write) {
        if (write == SplitWrite::Draw) {
            Draw(SplitPages, 2 * ImageWords);
            return true;
        }
        const auto previous = std::exchange(layout, Fermi2D::MemoryLayout::BlockLinear);
        bool blitted = true;
        Write(Lines + 0x2000, 9);
        for (int copy = 0; copy < 2; ++copy) {
            // The first one may go through guest memory, and leaves the image as if only read
            blitted &= TryBlit(Lines + 0x2000, Lines);
            CopyToLines(Lines, SplitPages, 2 * ImagePitch);
        }
        layout = previous;
        return blitted;
    }

    /// Whether a draw wrote to the first of the split pages, as it does on every driver, and
    /// whether it went on past it.
    struct SplitDraw {
        bool drew;
        bool strayed;
    };
    SplitDraw ReadSplitDraw() {
        return {Read(Other)[0] != 0, Read(Other + 0x1000)[0] != 0};
    }

    void SetDma(u32 byte_offset, u32 word) {
        channel.payload->maxwell_dma.CallMethod(system, byte_offset / 4, word, true);
    }

    void LaunchDma(u32 flags, u32 lines = 1) {
        SetDma(0x41c, lines);
        SetDma(MaxwellDMA::LaunchDmaMethod * 4,
               static_cast<u32>(MaxwellDMA::LaunchDMA::DataTransferType::NON_PIPELINED) | flags);
    }

    /// Writes a buffer from the CPU.
    void Write(GPUVAddr address, u32 value) {
        const std::vector<u32> words(ImageWords, value);
        memory->WriteBlock(address, words.data(), ImageBytes);
    }

    /// What the CPU reads at a GPU address once the GPU is done.
    std::vector<u32> Read(GPUVAddr address) {
        rasterizer->FlushRegion(DeviceBase + (address - GpuBase), ImageBytes,
                                VideoCommon::CacheType::All);
        std::vector<u32> words(ImageWords);
        std::memcpy(words.data(), Bytes(address), ImageBytes);
        return words;
    }
};

size_t Count(const std::vector<u32>& words, u32 value) {
    UNSCOPED_INFO("The first and last words are " << words.front() << " and " << words.back());
    return static_cast<size_t>(std::ranges::count(words, value));
}

} // Anonymous namespace

TEST_CASE("A dispatch adds to what a DMA fill left in its buffer, not to the image over it",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    f.layout = GENERATE(Fermi2D::MemoryLayout::Pitch, Fermi2D::MemoryLayout::BlockLinear);
    f.Blit(Storage, Copies);
    SECTION("the image holds the last dispatch's words") {
        f.Dispatch();
        f.Blit(Storage, Copies);
        CHECK(Count(f.Read(Copies), 1) == ImageWords);
    }
    SECTION("the image was written after the last dispatch") {
        f.Dispatch();
        f.Write(Other, 5);
        f.Blit(Other, Storage);
    }
    SECTION("the image was written and there is no buffer yet") {
        f.Write(Other, 5);
        f.Blit(Other, Storage);
    }
    f.Fill(0);
    f.Dispatch();
    CHECK(Count(f.Read(Storage), 1) == ImageWords);
    f.Blit(Storage, Copies);
    CHECK(Count(f.Read(Copies), 1) == ImageWords);
}

TEST_CASE("A dispatch adds to what a DMA copy left in its buffer, not to the image over it",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    f.Blit(Copies, Storage);
    // Guest memory doesn't have the words this writes, so the copy leaves the image as it is.
    f.Dispatch(Other);
    f.Dispatch(Other);
    f.Copy(Other, Storage);
    f.Dispatch();
    CHECK(Count(f.Read(Storage), 3) == ImageWords);
}

TEST_CASE("A dispatch adds to what one over part of the image left in its buffer",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    f.Blit(Storage, Copies);
    f.Dispatch();
    f.Dispatch(Storage, ImageWords / 2);
    f.Dispatch();
    const std::vector<u32> words = f.Read(Storage);
    CHECK(std::ranges::count(std::span{words}.first(ImageWords / 2), 3U) == ImageWords / 2);
    CHECK(std::ranges::count(std::span{words}.last(ImageWords / 2), 2U) == ImageWords / 2);
}

TEST_CASE("A dispatch adds to what the GPU wrote to the image over its buffer",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    f.Write(Other, 5);
    for (u32 frame = 0; frame < 2; ++frame) {
        CAPTURE(frame);
        // A clear by compute, then a write to the image, then a dispatch that needs both.
        f.Dispatch();
        f.Blit(Other, Storage);
        f.Dispatch();
        CHECK(Count(f.Read(Storage), 6) == ImageWords);
        f.Blit(Storage, Copies);
        CHECK(Count(f.Read(Copies), 6) == ImageWords);
    }
}

TEST_CASE("A DMA fill says nothing about an image its pages don't reach",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // Two pages: the one before the image, and one that isn't the image's
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    f.memory->Map(Split, DeviceBase + (Other - GpuBase), 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x1000, DeviceBase + (Other - GpuBase) + 0x4000, 0x1000,
                  Tegra::PTEKind::PITCH, false);
    f.Write(Copies, 5);
    f.Blit(Copies, Other + 0x1000);
    f.Fill(0, Split, 2 * ImageWords);
    f.Dispatch(Other + 0x1000);
    CHECK(Count(f.Read(Other + 0x1000), 6) == ImageWords);
}

TEST_CASE("A DMA fill over split pages leaves the bytes between them alone",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // Two pages, with the image's between them in device memory
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    constexpr GPUVAddr Image = Other + ImageBytes;
    f.memory->Map(Split, DeviceBase + (Other - GpuBase), 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x1000, DeviceBase + (Other - GpuBase) + 0x4000, 0x1000,
                  Tegra::PTEKind::PITCH, false);
    f.Write(Copies, 5);
    f.Blit(Copies, Image);
    // The buffer has the image's words from here on, so a later dispatch doesn't copy them
    f.Dispatch(Image);
    f.Dispatch(Other);
    f.Dispatch(Other + 0x4000);
    f.Fill(3, Split, 2 * ImageWords);
    f.Dispatch(Image);
    CHECK(Count(f.Read(Image), 7) == ImageWords);
    // Both pages of the fill reach their buffers
    f.Dispatch(Other);
    f.Dispatch(Other + 0x4000);
    CHECK(Count(f.Read(Other), 4) == ImageWords);
    CHECK(Count(f.Read(Other + 0x4000), 4) == ImageWords);
}

TEST_CASE("A dispatch adds to what a DMA fill over split pages left, not to the images over them",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // Two pages next to each other in device memory, and one further on
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    GPUVAddr image = Other;
    SECTION("an image on one of the pages") {
        f.memory->Map(Split, DeviceBase + (Other - GpuBase), 0x1000, Tegra::PTEKind::PITCH, false);
        f.memory->Map(Split + 0x1000, DeviceBase + (Other - GpuBase) + 0x4000, 0x1000,
                      Tegra::PTEKind::PITCH, false);
    }
    SECTION("an image over the end of the fill and its start") {
        image = Other + 0x800;
        f.memory->Map(Split, DeviceBase + (Other - GpuBase) + 0x1000, 0x1000,
                      Tegra::PTEKind::PITCH, false);
        f.memory->Map(Split + 0x1000, DeviceBase + (Other - GpuBase), 0x1000,
                      Tegra::PTEKind::PITCH, false);
    }
    f.Write(Copies, 5);
    f.Blit(Copies, image);
    f.Fill(3, Split, 2 * ImageWords);
    f.Dispatch(image);
    CHECK(Count(f.Read(image), 4) == ImageWords);
}

TEST_CASE("A DMA fill skips the pages without memory",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // Three pages, the middle one unmapped or reserved
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    if (GENERATE(false, true)) {
        f.memory->MapSparse(Split, 0x3000, false);
    }
    f.memory->Map(Split, DeviceBase + (Other - GpuBase), 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x2000, DeviceBase + (Other - GpuBase) + 0x4000, 0x1000,
                  Tegra::PTEKind::PITCH, false);
    for (u32 page = 0; page < 6; ++page) {
        f.Dispatch(Other + page * 0x1000);
    }
    f.Fill(3, Split, 3 * ImageWords);
    for (u32 page = 0; page < 6; ++page) {
        f.Dispatch(Other + page * 0x1000);
        CAPTURE(page);
        CHECK(Count(f.Read(Other + page * 0x1000), page % 4 == 0 ? 4 : 2) == ImageWords);
    }
}

TEST_CASE("A DMA fill that starts inside a word reaches the buffers",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    f.memory->Map(Split, DeviceBase + (Other - GpuBase), 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x1000, DeviceBase + (Other - GpuBase) + 0x4000, 0x1000,
                  Tegra::PTEKind::PITCH, false);
    f.Dispatch(Other);
    f.Dispatch(Other + 0x4000);
    // Two bytes of the first word on one page, the other six on the next
    f.Fill(0x04030201, Split + 0xffe, 2);
    f.Dispatch(Other);
    f.Dispatch(Other + 0x4000);
    const std::vector<u32> first = f.Read(Other);
    CHECK(first.back() == 0x02010001 + 1);
    CHECK(Count(first, 2) == ImageWords - 1);
    const std::vector<u32> second = f.Read(Other + 0x4000);
    CHECK(second[0] == 0x02010403 + 1);
    CHECK(second[1] == 0x00000403 + 1);
    CHECK(Count(second, 2) == ImageWords - 2);
}

TEST_CASE("A DMA fill over split pages starts and ends inside them",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    f.memory->Map(Split, DeviceBase + (Other - GpuBase), 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x1000, DeviceBase + (Other - GpuBase) + 0x4000, 0x1000,
                  Tegra::PTEKind::PITCH, false);
    f.Dispatch(Other);
    f.Dispatch(Other + 0x4000);
    f.Fill(3, Split + 0x800, ImageWords);
    f.Dispatch(Other);
    f.Dispatch(Other + 0x4000);
    const std::vector<u32> first = f.Read(Other);
    CHECK(std::count(first.begin(), first.begin() + 0x200, 2u) == 0x200);
    CHECK(std::count(first.begin() + 0x200, first.end(), 4u) == ImageWords - 0x200);
    const std::vector<u32> second = f.Read(Other + 0x4000);
    CHECK(std::count(second.begin(), second.begin() + 0x200, 4u) == 0x200);
    CHECK(std::count(second.begin() + 0x200, second.end(), 2u) == ImageWords - 0x200);
}

TEST_CASE("A dispatch adds to what a DMA fill that starts inside a word left, not to the image",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (GENERATE(false, true)) {
        f.Dispatch(Other); // Makes the buffer
    }
    f.Write(Copies, 5);
    f.Blit(Copies, Other);
    f.Fill(0x04030201, Other - 2, ImageWords + 1);
    f.Dispatch(Other);
    CHECK(Count(f.Read(Other), 0x02010403 + 1) == ImageWords);
}

TEST_CASE("A DMA fill that leaves the address space doesn't replace the images it would reach",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // The last page of the address space, and the one before it
    constexpr GPUVAddr Last = (1ULL << 32) - 0x1000;
    f.memory->Map(Last - 0x1000, DeviceBase + (Other - GpuBase) - 0x1000, 0x2000,
                  Tegra::PTEKind::PITCH, false);
    f.Dispatch(Other); // Makes the buffer
    f.Write(Copies, 5);
    f.Blit(Copies, Other);
    // It starts inside a word, so the host can't do it, and ends two bytes past the last page
    f.Fill(3, Last - 2, ImageWords + 1);
    f.Dispatch(Other);
    CHECK(Count(f.Read(Other), 6) == ImageWords);
}

TEST_CASE("A DMA fill that leaves the address space doesn't reach the buffers either",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // The last page of the address space
    constexpr GPUVAddr Last = (1ULL << 32) - 0x1000;
    f.memory->Map(Last, DeviceBase + (Other - GpuBase), 0x1000, Tegra::PTEKind::PITCH, false);
    f.Write(Other, 5);
    const bool image = GENERATE(false, true);
    CAPTURE(image);
    if (image) {
        f.Write(Copies, 5);
        f.Blit(Copies, Other);
    }
    f.Dispatch(Other); // The buffer and the image hold the same words
    SECTION("by one word") {
        f.Fill(3, Last, ImageWords + 1);
        f.Dispatch(Other);
        CHECK(Count(f.Read(Other), 7) == ImageWords);
    }
    SECTION("but not one that ends with it") {
        f.Fill(3, Last, ImageWords);
        f.Dispatch(Other);
        CHECK(Count(f.Read(Other), 4) == ImageWords);
    }
}

TEST_CASE("A dispatch adds to what a DMA copy left in part of an image's buffer",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    f.Write(Copies, 5);
    f.Blit(Copies, Other);
    f.Dispatch(Other); // The buffer and the image hold the same words
    // Whether guest memory has the copy's words too
    const bool gpu_written = GENERATE(false, true);
    CAPTURE(gpu_written);
    f.Write(Storage, gpu_written ? 2 : 3);
    if (gpu_written) {
        f.Dispatch(Storage);
    }
    f.Copy(Storage, Other, ImageBytes / 2);
    f.Dispatch(Other);
    const std::vector<u32> words = f.Read(Other);
    CHECK(Count(words, 4) == ImageWords / 2);
    CHECK(Count(words, 7) == ImageWords / 2);
}

TEST_CASE("A DMA copy over split pages doesn't keep a dispatch from an image's contents",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // Two pages that follow each other to the GPU, with another between them in device memory
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    constexpr DAddr First = DeviceBase + (Other - GpuBase);
    f.memory->Map(Split, First, 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x1000, First + 0x4000, 0x1000, Tegra::PTEKind::PITCH, false);
    SECTION("to them, and the image starts inside the page between them") {
        constexpr GPUVAddr Neighbour = Other + 0x1800;
        f.Write(Copies, 5);
        f.Blit(Copies, Neighbour);
        f.Dispatch(Neighbour); // The buffer and the image hold the same words
        f.Write(Storage, 3);
        f.Write(Storage + ImageBytes, 8);
        f.Copy(Storage, Split, 2 * ImageBytes);
        f.Dispatch(Neighbour);
        CHECK(Count(f.Read(Neighbour), 7) == ImageWords);
    }
    SECTION("from them, and the image has the copy's words already") {
        // Words that only the GPU has: 4 in the copy's pages, and 1 between them
        f.Write(Other, 3);
        f.Write(Other + 0x4000, 3);
        for (const GPUVAddr page : {Other, Other + 0x1000, Other + 0x4000}) {
            f.Dispatch(page);
        }
        f.Write(Copies, 4);
        f.Blit(Copies, Storage + ImageBytes);
        // Whether the buffer has the image's words before the copy too
        const bool dispatched = GENERATE(false, true);
        CAPTURE(dispatched);
        if (dispatched) {
            f.Write(Copies, 3);
            f.Blit(Copies, Storage + ImageBytes);
            f.Dispatch(Storage + ImageBytes);
        }
        f.Copy(Split, Storage, 2 * ImageBytes);
        f.Dispatch(Storage + ImageBytes);
        CHECK(Count(f.Read(Storage + ImageBytes), 5) == ImageWords);
    }
}

TEST_CASE("A GPU write over split pages doesn't keep a dispatch from an image's contents",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // Two pages that follow each other to the GPU, with another between them in device memory. The
    // image starts inside the page between them.
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    constexpr GPUVAddr Neighbour = Other + 0x1800;
    constexpr DAddr First = DeviceBase + (Other - GpuBase);
    f.memory->Map(Split, First, 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x1000, First + 0x4000, 0x1000, Tegra::PTEKind::PITCH, false);
    f.Write(Copies, 5);
    f.Blit(Copies, Neighbour);
    f.Dispatch(Neighbour); // The buffer and the image hold the same words
    u32 written = 1;       // In place of zeros
    SECTION("by a dispatch") {
        f.Dispatch(Split, 2 * ImageWords);
    }
    SECTION("by a draw") {
        f.Draw(Split, 2 * ImageWords);
    }
    SECTION("by a DMA copy from an image") {
        written = 9;
        f.layout = Fermi2D::MemoryLayout::BlockLinear;
        f.Write(Copies, 9);
        for (int copy = 0; copy < 2; ++copy) {
            // The first one goes through guest memory, and leaves the image as if only read
            f.Blit(Copies, Storage);
            f.CopyToLines(Storage, Split, 2 * ImagePitch);
        }
    }
    f.Dispatch(Neighbour);
    CHECK(Count(f.Read(Neighbour), 7) == ImageWords);
    // It went on past the first page instead of to the second one's place. Where storage buffers
    // bind sparse memory, only the DMA copy does.
    CHECK(f.Read(Other)[0] == written);
    if (written == 9) {
        CHECK(f.Read(Other + 0x1000)[0] == 9);
    }
}

/// Whether the draws to the split pages strayed. Says so if they didn't: what follows them then
/// passes whatever becomes of stray writes.
static bool DrawsStray(const Fixture::SplitDraw& draw) {
    REQUIRE(draw.drew);
    if (!draw.strayed) {
        WARN("Storage buffers bind sparse memory here: a draw over split pages doesn't stray");
    }
    return draw.strayed;
}

TEST_CASE("A dispatch adds to what a DMA fill or copy left after a GPU write over split pages",
          "[video_core][vulkan][compute_storage_images]") {
    const SplitWrite write = GENERATE(SplitWrite::Draw, SplitWrite::ImageCopy);
    CAPTURE(static_cast<int>(write));
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    f.MapSplit();
    f.Write(Copies, 5);
    f.Blit(Copies, Between);
    f.Dispatch(Between); // The buffer and the image hold the same words
    u32 expected = 4;
    bool fill_is_last = true;
    SECTION("a fill") {
        REQUIRE(f.TryWriteSplit(write));
        f.Fill(3, Between);
    }
    SECTION("a copy") {
        // Guest memory doesn't have the words, so the copy leaves the image as it is
        f.Write(Storage, 2);
        f.Dispatch(Storage);
        REQUIRE(f.TryWriteSplit(write));
        f.Copy(Storage, Between);
    }
    SECTION("the write is after the dispatch that took the fill") {
        REQUIRE(f.TryWriteSplit(write));
        f.Fill(3, Between);
        f.Dispatch(Between);
        REQUIRE(f.TryWriteSplit(write));
        expected = 5;
    }
    SECTION("the fill is elsewhere") {
        REQUIRE(f.TryWriteSplit(write));
        f.Fill(3, Storage);
        expected = 7;
    }
    SECTION("the write is after the fill") {
        f.Fill(3, Between);
        REQUIRE(f.TryWriteSplit(write));
        fill_is_last = false;
    }
    f.Dispatch(Between);
    const std::vector<u32> words = f.Read(Between);
    const bool strays = write != SplitWrite::Draw || DrawsStray(f.ReadSplitDraw());
    if (!fill_is_last && strays) {
        // The buffer may have lost the fill, which the image never got: its old words are left
        expected = 7;
    }
    CHECK(Count(words, expected) == ImageWords);
}

TEST_CASE("Transform feedback over split pages doesn't keep a dispatch from an image's contents",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (!f.vulkan.device->IsExtTransformFeedbackSupported()) {
        SKIP("The device has no VK_EXT_transform_feedback");
    }
    // As in the case above
    constexpr GPUVAddr Split = GpuBase + 0x100000;
    constexpr GPUVAddr Neighbour = Other + 0x1800;
    constexpr DAddr First = DeviceBase + (Other - GpuBase);
    f.memory->Map(Split, First, 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(Split + 0x1000, First + 0x4000, 0x1000, Tegra::PTEKind::PITCH, false);
    f.Write(Copies, 5);
    f.Blit(Copies, Neighbour);
    f.Dispatch(Neighbour); // The buffer and the image hold the same words
    f.StartCapture(Split, 2 * ImageBytes);
    f.Draw(Storage, 2 * ImageWords);
    f.StopCapture();
    // A fill after it is what the dispatch finds
    const bool filled = GENERATE(false, true);
    CAPTURE(filled);
    if (filled) {
        f.Fill(3, Neighbour);
    }
    f.Dispatch(Neighbour);
    CHECK(Count(f.Read(Neighbour), filled ? 4 : 7) == ImageWords);
    CHECK(Count(f.Read(Other), std::bit_cast<u32>(9.0f)) == ImageWords);
}

/// Has the GPU take an image from a software write under it, and checks what a dispatch finds.
/// Returns whether the split is set to have its back post such writes to the render thread.
static bool CheckRefreshedImage(Fixture& f) {
    // The same page as block linear memory: copies to it are done in software
    constexpr GPUVAddr Tiled = GpuBase + 0x100000;
    f.memory->Map(Tiled, DeviceBase + (Storage - GpuBase), 0x1000, Tegra::PTEKind::GENERIC_16BX2,
                  false);
    std::vector<u32> refreshed;
    std::vector<u32> stored;
    bool blitted = true;
    bool posts = false;
    auto& split = VideoCommon::GpuSplit::Get();
    split.Run([&] {
        posts = VideoCommon::GpuSplit::InvalidatesOnBack() &&
                split.Posts(VideoCommon::GpuSplit::PostedOp::Invalidation);
        f.Write(Copies, 5);
        blitted &= f.TryBlit(Copies, Storage);
        f.Dispatch(); // The buffer and the image hold the same words
        // Command lists read back only the buffers. The back of the split keeps the write below
        // to itself only if they have nothing left to read back there.
        f.rasterizer->FlushRegion(DeviceBase + (Storage - GpuBase), ImageBytes,
                                  VideoCommon::CacheType::BufferCache);
        f.Write(Other, 20);
        f.Copy(Other, Tiled);
        f.memory->FlushCaching(); // As the engines do before their work
        blitted &= f.TryBlit(Storage, Copies);
        refreshed = f.Read(Copies);
        f.Dispatch();
        stored = f.Read(Storage);
    });
    REQUIRE(blitted);
    CHECK(Count(refreshed, 20) == ImageWords);
    CHECK(Count(stored, 21) == ImageWords);
    return posts;
}

TEST_CASE("A dispatch takes what an image was refreshed with if the buffers weren't told",
          "[video_core][vulkan][compute_storage_images]") {
    const ScopedSkipInvalidation skip{GENERATE(false, true)};
    CAPTURE(Settings::values.skip_cpu_inner_invalidation.GetValue());
    const auto fixture = std::make_unique<Fixture>();
    CHECK_FALSE(CheckRefreshedImage(*fixture));
}

TEST_CASE("A dispatch takes what the render thread refreshed an image with",
          "[video_core][vulkan][compute_storage_images][gpu_split][render_follower]") {
    const ScopedSkipInvalidation skip{GENERATE(false, true)};
    CAPTURE(Settings::values.skip_cpu_inner_invalidation.GetValue());
    const ScopedRenderThread render_thread;
    const auto fixture = std::make_unique<Fixture>();
    if (!fixture->scheduler.RenderRecordersEnabled()) {
        SKIP("The render thread is off in the environment or for this driver");
    }
    // The split only runs for Switch 2 games. Set before, it had the channel read the programs
    // here as that console's.
    Tegra::g_nx2_ampere.store(true);
    auto& split = VideoCommon::GpuSplit::Get();
    split.MaybeStart(fixture->system);
    SCOPE_EXIT {
        split.Stop();
    };
    if (!split.Active() || !CheckRefreshedImage(*fixture)) {
        SKIP("The split, or its posting of these writes, is off in the environment");
    }
}

/// Runs a dispatch with the render thread held back. Returns whether it was only recorded: one
/// that is handed over whole waits for that thread, which goes on by itself after a while. The
/// time is long for busy machines: a dispatch that is recorded never waits for it.
static bool DispatchRecorded(Fixture& f, GPUVAddr address) {
    struct Hold {
        std::binary_semaphore go{0};
        std::binary_semaphore done{0};
        bool timed_out{};
    };
    f.SetStorage(address, ImageWords); // Can wait for the render thread too
    const auto hold = std::make_shared<Hold>();
    VideoCommon::GpuSplit::Get().PostOp(VideoCommon::GpuSplit::PostedOp::IdleHook, [hold] {
        hold->timed_out = !hold->go.try_acquire_for(std::chrono::seconds{10});
        hold->done.release();
    });
    f.LaunchCompute();
    hold->go.release();
    hold->done.acquire();
    return !hold->timed_out;
}

TEST_CASE("A dispatch recorded for the render thread adds to what a DMA fill or copy left",
          "[video_core][vulkan][compute_storage_images][gpu_split][render_follower]") {
    // A dispatch takes the stray writes when the back of the split records it, and the render
    // thread tells the images when it plays it. The last one here is recorded before it plays.
    enum class Order {
        WriteFill,
        WriteCopy,
        /// Another dispatch takes the write: the fill has to wait until that one was played
        WriteDispatchFill,
        /// The last dispatch takes the write
        FillWrite,
    };
    const Order order =
        GENERATE(Order::WriteFill, Order::WriteCopy, Order::WriteDispatchFill, Order::FillWrite);
    const SplitWrite write = GENERATE(SplitWrite::Draw, SplitWrite::ImageCopy);
    CAPTURE(static_cast<int>(order), static_cast<int>(write));
    const ScopedRenderThread render_thread;
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (!f.scheduler.RenderRecordersEnabled()) {
        SKIP("The render thread is off in the environment or for this driver");
    }
    // As in the case above
    Tegra::g_nx2_ampere.store(true);
    auto& split = VideoCommon::GpuSplit::Get();
    split.MaybeStart(f.system);
    SCOPE_EXIT {
        split.Stop();
    };
    if (!split.Active()) {
        SKIP("The split is off in the environment");
    }
    f.MapSplit();
    bool records = false;
    bool written = true;
    bool recorded = true;
    std::vector<u32> words;
    split.Run([&] {
        records = split.CanPostRenderCallback() && VideoCommon::GpuSplit::UnlendsDispatch();
        if (!records) {
            return;
        }
        f.Write(Copies, 5);
        written &= f.TryBlit(Copies, Between);
        f.Dispatch(Between); // The buffer and the image hold the same words
        // Dispatches are handed over whole until their pipeline, which a worker builds, is there
        split.LendRender([&] { f.scheduler.Finish(); });
        if (order == Order::WriteCopy) {
            // Guest memory doesn't have the words, so the copy leaves the image as it is
            f.Write(Storage, 2);
            f.Dispatch(Storage);
        }
        if (order == Order::FillWrite) {
            f.Fill(3, Between);
        }
        written &= f.TryWriteSplit(write);
        if (order == Order::WriteDispatchFill) {
            recorded &= DispatchRecorded(f, Storage);
        }
        if (order == Order::WriteCopy) {
            f.Copy(Storage, Between);
        } else if (order != Order::FillWrite) {
            f.Fill(3, Between);
        }
        recorded &= DispatchRecorded(f, Between);
        words = f.Read(Between);
    });
    if (!records) {
        SKIP("Dispatches aren't recorded for the render thread in this environment");
    }
    REQUIRE(written);
    CHECK(recorded);
    bool strays = true;
    if (write == SplitWrite::Draw) {
        Fixture::SplitDraw draw{};
        split.Run([&] { draw = f.ReadSplitDraw(); });
        strays = DrawsStray(draw);
    }
    // The buffer may have lost a fill before the write: the image's old words are left
    CHECK(Count(words, order == Order::FillWrite && strays ? 7 : 4) == ImageWords);
}

namespace {

/// A guest CPU read of a page, as the core does it (GPU::OnCPURead). Returns its first word.
u32 GuestRead(Fixture& f, GPUVAddr address) {
    const DAddr device_addr = DeviceBase + (address - GpuBase);
    auto& rasterizer = *f.rasterizer;
    const auto area = rasterizer.GetFlushArea(device_addr, sizeof(u32));
    if (!area.preemtive) {
        const u64 size = area.end_address - area.start_address;
        if (!area.in_flight) {
            VideoCommon::GpuSplit::Get().Run(
                [&] { rasterizer.FlushRegionForRead(area.start_address, size); });
        }
        rasterizer.FinishRead(area.start_address, size);
    }
    u32 word;
    std::memcpy(&word, f.Bytes(address), sizeof(word));
    return word;
}

} // Anonymous namespace

TEST_CASE("A dispatch brings the bytes a later read counts on, played or skipped",
          "[video_core][vulkan][compute_storage_images][gpu_split][render_follower]"
          "[skipped_dispatch]") {
    using Access = VideoCommon::RasterizerTestAccess;
    enum class Kind {
        Nothing,          ///< The dispatch runs
        Unmapped,         ///< Its indirect arguments aren't mapped
        SlotReleased,     ///< It runs: its list slot is released first, but keeps its words
        SlotAndNewBuffer, ///< The same, with a copy to the buffer it made still to be recorded
        Configure,        ///< Its descriptors can't be set
    };
    const Kind kind = GENERATE(Kind::Nothing, Kind::Unmapped, Kind::SlotReleased,
                               Kind::SlotAndNewBuffer, Kind::Configure);
    CAPTURE(static_cast<int>(kind));
    const ScopedRenderThread render_thread;
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (!f.scheduler.RenderRecordersEnabled()) {
        SKIP("The render thread is off in the environment or for this driver");
    }
    if (kind == Kind::Unmapped && !f.vulkan.device->HasNullDescriptor()) {
        SKIP("The device has no null descriptors: the dispatch reads its arguments from a buffer");
    }
    // As in the cases above
    Tegra::g_nx2_ampere.store(true);
    // Only a Switch 2 channel's buffers come back when the guest reads them, others at each fence
    f.memory->EnableNativeTiling();
    auto& split = VideoCommon::GpuSplit::Get();
    split.MaybeStart(f.system);
    SCOPE_EXIT {
        split.Stop();
    };
    if (!split.Active()) {
        SKIP("The split is off in the environment");
    }
    auto& compute = f.channel.payload->kepler_compute;
    auto& buffer_cache = Access::Buffers(*f.rasterizer);
    auto& read_downloads = Access::ReadDownloads(buffer_cache);
    auto& indirect_address = Access::IndirectAddress(compute);
    auto& list_slot = Access::ListSlot(compute);
    constexpr DAddr Page = DeviceBase + (Storage - GpuBase);
    constexpr GPUVAddr NotMapped = GpuBase + 0x4000000;
    const auto drain = [&] { split.Run([&] { split.LendRender([&] { f.scheduler.Finish(); }); }); };

    bool records = false;
    split.Run([&] {
        records = split.CanPostRenderCallback() && VideoCommon::GpuSplit::UnlendsDispatch();
        if (records) {
            f.Dispatch(Other); // Builds the pipeline: until then dispatches are handed over whole
        }
    });
    if (!records) {
        SKIP("Dispatches aren't recorded for the render thread in this environment");
    }
    drain();
    // Two GPU writes the guest reads: the next ones are downloaded early. A fill isn't one, as it
    // writes guest memory too.
    split.Run([&] { f.Fill(0xf); });
    for (const u32 value : {0x10u, 0x11u}) {
        split.Run([&] { f.Dispatch(); });
        REQUIRE(GuestRead(f, Storage) == value);
    }
    split.Run([&] {
        // Past what a frame downloads early, only the buffer has the write: guest memory is behind
        const auto set_early_bytes = [&](u64 bytes) {
            std::scoped_lock lock{buffer_cache.mutex};
            Access::EarlyBytes(buffer_cache) = bytes;
        };
        set_early_bytes(u64{1} << 40);
        f.Dispatch();
        set_early_bytes(0);
    });
    drain();
    u32 stale;
    std::memcpy(&stale, f.Bytes(Storage), sizeof(stale));
    REQUIRE(stale == 0x11);
    REQUIRE(read_downloads.empty());

    struct Hold {
        std::binary_semaphore go{0};
        std::binary_semaphore done{0};
        bool timed_out{};
    };
    const auto hold = std::make_shared<Hold>();
    std::optional<u32> slot;
    const bool uses_slot = kind == Kind::SlotReleased || kind == Kind::SlotAndNewBuffer;
    if (uses_slot) {
        slot = f.rasterizer->Nx2AcquireListSlot();
        REQUIRE(slot);
        // The slot has the dispatch's grid
        const std::array<u32, 3> grid{ImageWords, 1, 1};
        f.memory->WriteBlock(Between, grid.data(), sizeof(grid));
        split.Run([&] {
            f.rasterizer->Nx2SnapshotListWords(DeviceBase + (Between - GpuBase),
                                               static_cast<u32>(grid.size()), *slot);
        });
        drain();
    }
    size_t downloads = 0;
    size_t copies = 0;
    Vulkan::ComputePipeline* pipeline{};
    decltype(read_downloads.front().pending) pending;
    split.Run([&] {
        // A larger binding than any before makes a buffer that takes the old one's bytes
        f.SetStorage(Storage, kind == Kind::SlotAndNewBuffer ? 0x11000 / sizeof(u32) : ImageWords);
        split.PostOp(VideoCommon::GpuSplit::PostedOp::IdleHook, [hold] {
            hold->timed_out = !hold->go.try_acquire_for(std::chrono::seconds{10});
            hold->done.release();
        });
        if (kind == Kind::Unmapped) {
            indirect_address = NotMapped;
        }
        list_slot = slot;
        f.LaunchCompute();
        indirect_address.reset();
        list_slot.reset();
        downloads = read_downloads.size();
        if (downloads != 0) {
            pending = read_downloads.back().pending;
            copies = read_downloads.back().copies.size();
        }
        if (slot) {
            f.rasterizer->Nx2ReleaseListSlot(*slot);
        }
        if (kind == Kind::Configure) {
            u64 key{};
            pipeline = Access::Pipelines(*f.rasterizer).UnlentComputePipeline(key);
            if (pipeline) {
                ++Access::DescriptorEntries(*pipeline);
            }
        }
        hold->go.release();
        hold->done.acquire();
    });
    drain();
    if (pipeline) {
        --Access::DescriptorEntries(*pipeline);
    }
    // Recorded, not handed over, and with the page's download: or nothing below says anything
    REQUIRE_FALSE(hold->timed_out);
    REQUIRE(downloads == 1);
    REQUIRE(copies != 0);
    REQUIRE(pending);
    REQUIRE((pipeline != nullptr) == (kind == Kind::Configure));

    const u64 tick = pending->tick.load();
    CHECK(tick != 0);
    CHECK(tick != ~u64{0});
    const u32 expected = kind == Kind::Nothing || uses_slot ? 0x13 : 0x12;
    CHECK(GuestRead(f, Storage) == expected);
    bool modified = true;
    split.Run([&] {
        std::scoped_lock lock{buffer_cache.mutex};
        modified = buffer_cache.IsRegionGpuModified(Page, ImageBytes);
    });
    CHECK_FALSE(modified);
    // The next dispatch finds the same bytes
    split.Run([&] { f.Dispatch(); });
    CHECK(GuestRead(f, Storage) == expected + 1);
    CHECK(Count(f.Read(Storage), expected + 1) == ImageWords);
}

TEST_CASE("A Switch 2 clear of a colour target to zero reaches the buffers under it",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // The host can't fill from inside a word: the guest write tells the buffers then
    const u32 offset = GENERATE(0u, 2u);
    f.Dispatch(Other);
    {
        // Only for the clear: a Switch 2 dispatch takes another kind of program
        const bool ampere = Tegra::g_nx2_ampere.exchange(true);
        SCOPE_EXIT {
            Tegra::g_nx2_ampere = ampere;
            Tegra::Nx2ClearGpuWrittenPages();
        };
        Tegra::Nx2MarkGpuWritten(DeviceBase + (Other - GpuBase), ImageBytes); // As the dispatch
        f.ClearColour(Other + offset);
    }
    f.Dispatch(Other);
    const std::vector<u32> words = f.Read(Other);
    CAPTURE(offset);
    CHECK(words[0] == (offset == 0 ? 1 : 2));
    CHECK(Count(words, 1) == (offset == 0 ? ImageWords : ImageWords - 1));
}

TEST_CASE("A dispatch over an image that takes a depth target's contents isn't in a render pass",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    f.layout = Fermi2D::MemoryLayout::BlockLinear;
    f.format = Tegra::RenderTargetFormat::R32_FLOAT;
    f.Blit(Other, Storage);
    SECTION("a DMA fill replaced both") {
        f.ClearDepth(1.0f);
        f.Fill(0);
        f.Dispatch();
        CHECK(Count(f.Read(Storage), 1) == ImageWords);
    }
    SECTION("the last dispatch wrote the colour image") {
        f.ClearDepth(1.0f);
        f.Dispatch();
        f.Dispatch();
        CHECK(Count(f.Read(Storage), 0x3f800002) == ImageWords);
    }
    f.scheduler.Finish();
    CHECK(f.watch.dispatches != 0);
    CHECK(f.watch.dispatches_in_pass == 0);
}

TEST_CASE("A dispatch leaves a target it can't take scaled",
          "[video_core][vulkan][compute_storage_images]") {
    const auto fixture = std::make_unique<Fixture>(Settings::ResolutionSetup::Res2X);
    auto& f = *fixture;
    // Multisampled images aren't copied to buffers. Scaling this one down would draw it.
    f.ClearDepth(1.0f, 32, 32, Tegra::Texture::MsaaMode::Msaa2x2);
    f.scheduler.Finish();
    const std::vector<u32> cleared = f.watch.pass_widths;
    REQUIRE_FALSE(cleared.empty());
    REQUIRE(cleared.back() == 32); // 16 pixels at 2x
    f.Dispatch();
    f.scheduler.Finish();
    CHECK(f.watch.pass_widths == cleared);
    CHECK(f.watch.dispatches != 0);
    CHECK(f.watch.dispatches_in_pass == 0);
}

TEST_CASE("A pipeline that the driver rejects doesn't keep its shader modules",
          "[video_core][vulkan][failed_pipeline]") {
    const bool compute = GENERATE(true, false);
    CAPTURE(compute);
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    // The rest of the rasterizer makes some of its own. The fixture's watch restores these later.
    static std::mutex mutex;
    static std::set<VkShaderModule> modules;
    static u32 rejected;
    static PFN_vkCreateShaderModule create;
    static PFN_vkDestroyShaderModule destroy;
    modules.clear();
    rejected = 0;
    auto& dispatch = const_cast<Vulkan::vk::DeviceDispatch&>(f.vulkan.device->GetDispatchLoader());
    create = dispatch.vkCreateShaderModule;
    destroy = dispatch.vkDestroyShaderModule;
    dispatch.vkCreateShaderModule = [](VkDevice device, const VkShaderModuleCreateInfo* info,
                                       const VkAllocationCallbacks* callbacks,
                                       VkShaderModule* module) {
        const VkResult result = create(device, info, callbacks, module);
        std::scoped_lock lock{mutex};
        if (result == VK_SUCCESS) {
            modules.insert(*module);
        }
        return result;
    };
    dispatch.vkDestroyShaderModule = [](VkDevice device, VkShaderModule module,
                                        const VkAllocationCallbacks* callbacks) {
        {
            std::scoped_lock lock{mutex};
            modules.erase(module);
        }
        destroy(device, module, callbacks);
    };
    dispatch.vkCreateComputePipelines = [](VkDevice, VkPipelineCache, u32,
                                           const VkComputePipelineCreateInfo*,
                                           const VkAllocationCallbacks*, VkPipeline*) {
        std::scoped_lock lock{mutex};
        ++rejected;
        return VK_ERROR_UNKNOWN;
    };
    dispatch.vkCreateGraphicsPipelines = [](VkDevice, VkPipelineCache, u32,
                                            const VkGraphicsPipelineCreateInfo*,
                                            const VkAllocationCallbacks*, VkPipeline*) {
        std::scoped_lock lock{mutex};
        ++rejected;
        return VK_ERROR_UNKNOWN;
    };
    if (compute) {
        f.Dispatch();
    } else {
        f.Draw(Storage, ImageWords);
    }
    f.scheduler.Finish();
    {
        std::scoped_lock lock{mutex};
        CHECK(rejected != 0);
        CHECK(modules.empty());
    }
    CHECK(Count(f.Read(Storage), 0) == ImageWords); // It was skipped
}

namespace {
/// Draws to render passes of any width, with a program that writes the storage buffer or only
/// reads it.
struct PassDraws {
    explicit PassDraws(Fixture& f_) : f{f_} {
        auto load_only = AddOnePerVertex;
        std::ranges::replace(load_only, 0xeedc200000070003ULL, 0x50b0000000070f00ULL); // STG, NOP
        std::memcpy(f.Bytes(LoadOnly), load_only.data(), sizeof(load_only));
    }

    void Draw(GPUVAddr address, u32 words, u32 pass_width, bool writes) {
        auto& maxwell = f.channel.payload->maxwell_3d;
        f.SetDraw(address, words);
        maxwell.regs.surface_clip.width.Assign(pass_width);
        maxwell.regs.pipelines[1].offset =
            static_cast<u32>((writes ? VertexProgram : LoadOnly) - Program);
        maxwell.draw_manager.DrawArray(maxwell, Topology::Points, 0, words, 0, 1);
    }

    static constexpr GPUVAddr LoadOnly = Program + 0x2030;
    Fixture& f;
};

/// Whether a game's wait can leave its render pass active in this environment
bool PutsOffWaits(const Vulkan::Device& device) {
    const char* const value = std::getenv("EDEN_NX2_DEFER_WFI");
    return device.IsMoltenVK() || value == nullptr || std::string_view{value} != "0";
}
} // Anonymous namespace

TEST_CASE("A game's wait inside a render pass orders the writes before it",
          "[video_core][vulkan][compute_storage_images][game_wait]") {
    using Kind = WatchedCommand::Kind;
    enum class Writer { EarlierPass, SamePass, BothPasses, Capture, Dispatch };
    const auto writer = GENERATE(Writer::EarlierPass, Writer::SamePass, Writer::BothPasses,
                                 Writer::Capture, Writer::Dispatch);
    const auto reader = GENERATE(Kind::Draw, Kind::DrawIndexed, Kind::Dispatch, Kind::CopyToImage);
    // Whether the worker thread has the start of the pass when the wait comes
    const bool handed_over = GENERATE(false, true);
    CAPTURE(static_cast<int>(writer), static_cast<int>(reader), handed_over);
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    auto& maxwell = f.channel.payload->maxwell_3d;
    if (writer == Writer::Capture && !f.vulkan.device->IsExtTransformFeedbackSupported()) {
        SKIP("The device has no VK_EXT_transform_feedback");
    }
    const bool wrote_in_pass = writer == Writer::SamePass || writer == Writer::BothPasses;
    PassDraws draws{f};
    f.layout = Fermi2D::MemoryLayout::BlockLinear;
    f.Write(Storage, 9);
    f.Blit(Storage, Lines);
    // The first turn makes the buffers. Its uploads bring barriers of their own
    for (u32 turn = 0; turn < 2; ++turn) {
        f.scheduler.Finish();
        CommandWatch::Forget();
        if (writer == Writer::Dispatch) {
            f.Dispatch(Copies);
        } else if (writer == Writer::Capture) {
            f.StartCapture(Copies, ImageBytes);
            draws.Draw(Storage, ImageWords, ImageWidth, false);
            f.StopCapture();
        } else if (writer != Writer::SamePass) {
            if (handed_over) {
                f.Dispatch(Copies); // For the hand-over to order, but not what the draw writes
            }
            // Two passes that write the same words would need a wait between them
            draws.Draw(writer == Writer::BothPasses ? Storage : Copies, ImageWords, ImageWidth,
                       true);
            if (handed_over) {
                f.scheduler.DispatchWork();
            }
        }
        if (wrote_in_pass) {
            draws.Draw(Copies, ImageWords, ImageWidth / 2, true);
        }
        draws.Draw(Other, 1, ImageWidth / 2, false);
        if (handed_over) {
            f.scheduler.DispatchWork();
        }
        maxwell.CallMethod(f.system, WaitForIdle, 0, true);
        if (reader == Kind::Draw) {
            draws.Draw(Copies, ImageWords, ImageWidth / 2, true);
        } else if (reader == Kind::DrawIndexed) {
            f.SetDraw(Storage, ImageWords);
            auto& index_buffer = maxwell.regs.index_buffer;
            index_buffer.format = Tegra::Engines::Maxwell3D::Regs::IndexFormat::UnsignedInt;
            index_buffer.start_addr_high = static_cast<u32>(Copies >> 32);
            index_buffer.start_addr_low = static_cast<u32>(Copies);
            index_buffer.limit_addr_high = static_cast<u32>((Copies + ImageBytes - 1) >> 32);
            index_buffer.limit_addr_low = static_cast<u32>(Copies + ImageBytes - 1);
            maxwell.draw_manager.DrawIndex(maxwell, Topology::Points, 0, 8, 0, 0, 1);
        } else if (reader == Kind::Dispatch) {
            f.Dispatch(Copies);
        } else {
            f.CopyFromLines(Copies, Lines);
        }
    }
    f.scheduler.Finish();

    // What the last command does with the buffer
    const auto [stage, access] = [reader]() -> std::pair<VkPipelineStageFlags2, VkAccessFlags2> {
        constexpr VkAccessFlags2 Both = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        switch (reader) {
        case Kind::Draw:
            return {VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, Both};
        case Kind::DrawIndexed:
            return {VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_INDEX_READ_BIT};
        case Kind::Dispatch:
            return {VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, Both};
        default:
            return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        }
    }();
    const auto [write_stage,
                write_access] = [writer]() -> std::pair<VkPipelineStageFlags2, VkAccessFlags2> {
        switch (writer) {
        case Writer::Dispatch:
            return {VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT};
        case Writer::Capture:
            return {VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT,
                    VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT};
        default:
            return {VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT};
        }
    }();
    const auto has_stage = [](VkPipelineStageFlags2 stages, VkPipelineStageFlags2 wanted) {
        constexpr VkPipelineStageFlags2 Graphics = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                                   VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                                                   VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT;
        return (stages & (wanted | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) != 0 ||
               ((wanted & Graphics) != 0 && (stages & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) != 0);
    };
    const auto has_access = [](VkAccessFlags2 accesses, VkAccessFlags2 wanted) {
        constexpr VkAccessFlags2 Writes =
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT;
        const bool reads = (wanted & ~Writes) == 0 || (accesses & VK_ACCESS_MEMORY_READ_BIT) != 0 ||
                           (accesses & wanted & ~Writes) != 0;
        const bool writes = (wanted & Writes) == 0 ||
                            (accesses & (VK_ACCESS_MEMORY_WRITE_BIT | (wanted & Writes))) != 0;
        return reads && writes;
    };
    const auto& commands = CommandWatch::commands;
    auto first = std::ranges::find(
        commands, writer == Writer::Dispatch ? Kind::Dispatch : Kind::Draw, &WatchedCommand::kind);
    if (writer == Writer::BothPasses && first != commands.end()) {
        first = std::ranges::find(first + 1, commands.end(), Kind::Draw, &WatchedCommand::kind);
    }
    const auto last =
        std::ranges::find(commands.rbegin(), commands.rend(), reader, &WatchedCommand::kind);
    REQUIRE(first != commands.end());
    REQUIRE(last != commands.rend());
    REQUIRE(first < last.base() - 1);
    CHECK(std::any_of(first, last.base() - 1, [&](const WatchedCommand& command) {
        return command.kind == Kind::Barrier && has_stage(command.src_stages, write_stage) &&
               has_access(command.src_access, write_access) &&
               has_stage(command.dst_stages, stage) && has_access(command.dst_access, access);
    }));

    // The wait ends the pass only if the pass wrote the buffer.
    if (reader == Kind::Draw && PutsOffWaits(*f.vulkan.device)) {
        const std::vector<u32> passes = CommandWatch::pass_widths;
        std::vector<u32> expected;
        if (writer != Writer::SamePass && writer != Writer::Dispatch) {
            expected.push_back(ImageWidth);
        }
        expected.push_back(ImageWidth / 2);
        if (wrote_in_pass) {
            expected.push_back(ImageWidth / 2);
        }
        CHECK(passes == expected);
    }
}

TEST_CASE("A game's wait with no writes to order leaves the render pass alone",
          "[video_core][vulkan][compute_storage_images][game_wait]") {
    const bool handed_over = GENERATE(false, true);
    CAPTURE(handed_over);
    const auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (!PutsOffWaits(*f.vulkan.device)) {
        SKIP("Waits aren't put off in this environment");
    }
    auto& maxwell = f.channel.payload->maxwell_3d;
    PassDraws draws{f};
    f.Dispatch(Copies);
    // The first turn's wait orders the dispatch
    for (u32 turn = 0; turn < 2; ++turn) {
        f.scheduler.Finish();
        CommandWatch::Forget();
        draws.Draw(Other, 1, ImageWidth, false);
        if (handed_over) {
            f.scheduler.DispatchWork();
        }
        maxwell.CallMethod(f.system, WaitForIdle, 0, true);
        draws.Draw(Other, 1, ImageWidth, false);
    }
    f.scheduler.Finish();
    CHECK(CommandWatch::pass_widths == std::vector<u32>{ImageWidth});
    CHECK(std::ranges::none_of(CommandWatch::commands, [](const WatchedCommand& command) {
        return command.kind == WatchedCommand::Kind::Barrier &&
               command.dst_stages == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }));
}

TEST_CASE("A draw without a rasterizer waits for its pipeline so its storage writes happen",
          "[video_core][vulkan][compute_storage_images][async_draw]") {
    const auto fixture = std::make_unique<Fixture>(Settings::ResolutionSetup::Res1X, true);
    auto& f = *fixture;
    f.Write(Storage, 0);
    f.Draw(Storage, ImageWords);
    CHECK(Count(f.Read(Storage), 1) == ImageWords);
}

TEST_CASE("A transform feedback draw waits for its pipeline so its buffer is written",
          "[video_core][vulkan][compute_storage_images][async_draw]") {
    const auto fixture = std::make_unique<Fixture>(Settings::ResolutionSetup::Res1X, true);
    auto& f = *fixture;
    if (!f.vulkan.device->IsExtTransformFeedbackSupported()) {
        SKIP("The device has no VK_EXT_transform_feedback");
    }
    f.Write(Other, 0);
    auto& regs = f.channel.payload->maxwell_3d.regs;
    regs.transform_feedback_enabled = 1;
    auto& target = regs.transform_feedback.buffers[0];
    target.enable = 1;
    target.address_high = static_cast<u32>(Other >> 32);
    target.address_low = static_cast<u32>(Other);
    target.size = ImageBytes;
    regs.transform_feedback.controls[0].varying_count.Assign(1);
    regs.transform_feedback.controls[0].stride = sizeof(u32);
    regs.stream_out_layout[0][0].attribute0.Assign(0x80 / sizeof(u32));
    f.Draw(Storage, ImageWords);
    regs.transform_feedback_enabled = 0;
    CHECK(Count(f.Read(Other), std::bit_cast<u32>(9.0f)) == ImageWords);
}
