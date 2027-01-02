// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unistd.h>

#include "common/atomic_ref.h"
#include "common/cpu_features.h"
#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/device_memory.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet_manager.h"
#include "tests/core/arm_cpu_guest_layout.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/host1x/host1x.h"
#include "video_core/memory_manager.h"
#include "video_core/pte_kind.h"
#include "video_core/renderer_base.h"
#include "video_core/textures/texture.h"

// Last: Vulkan's headers bring X11's macros, which break enumerators in the headers above
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"

#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

// X11 makes it a macro, and it's an enumerator of SystemResultStatus
#undef Success

extern "C" const char arm_cpu_guest_begin[ARM_GUEST_IMAGE_SIZE];

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() {
        UpdateCurrentFramebufferLayout(1280, 720);
    }

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }

    bool IsShown() const override {
        return true;
    }
};

struct GuestReport {
    u32 stage;
    u32 mode;
    u64 thread_id;
    u64 frequency;
    u64 compute_ticks;
    u64 svc_ticks;
};
static_assert(offsetof(GuestReport, stage) == ARM_GUEST_STAGE);
static_assert(offsetof(GuestReport, mode) == ARM_GUEST_MODE);
static_assert(offsetof(GuestReport, thread_id) == ARM_GUEST_THREAD_ID);
static_assert(offsetof(GuestReport, frequency) == ARM_GUEST_FREQUENCY);
static_assert(offsetof(GuestReport, compute_ticks) == ARM_GUEST_COMPUTE_TICKS);
static_assert(offsetof(GuestReport, svc_ticks) == ARM_GUEST_SVC_TICKS);

struct ExitThread {
    u64 thread_id;
    u64 native_tls;
    bool fault_thread_suspended;
};

const char* StageName(u32 stage) {
    switch (stage) {
    case ARM_GUEST_CHECK_SVC:
        return "SVC arguments and results";
    case ARM_GUEST_CHECK_TLS:
        return "TLS registers";
    case ARM_GUEST_CHECK_TIMER:
        return "guest counter and timed sleep";
    case ARM_GUEST_CHECK_EXCLUSIVES:
        return "exclusive load/store";
    case ARM_GUEST_CHECK_PREEMPTION:
        return "same-core preemption and TLS isolation";
    case ARM_GUEST_CHECK_FAULT:
        return "guest data fault";
    case ARM_GUEST_CHECK_BENCHMARK:
        return "benchmark";
    case ARM_GUEST_CHECK_TRACKED:
        return "writes to a page the GPU reads";
    case ARM_GUEST_PASS:
        return "pass";
    default:
        return "before guest entry";
    }
}

constexpr int EXIT_SKIPPED = 77;

bool HasVulkan() {
    const auto library = Vulkan::OpenLibrary();
    if (!library) {
        return false;
    }
    try {
        Vulkan::vk::InstanceDispatch dld;
        return !Vulkan::CreateInstance(*library, dld, VK_API_VERSION_1_1)
                    .EnumeratePhysicalDevices()
                    .empty();
    } catch (const Vulkan::vk::Exception&) {
        return false;
    }
}

/// The Vulkan rasterizer on the first device, without a surface.
class SurfacelessRenderer final : public VideoCore::RendererBase {
public:
    SurfacelessRenderer(Core::System& system, Core::Frontend::EmuWindow& window)
        : RendererBase{window, window.CreateSharedContext()}, library{Vulkan::OpenLibrary()},
          instance{Vulkan::CreateInstance(*library, dld, VK_API_VERSION_1_1)},
          device{*instance,
                 Vulkan::vk::PhysicalDevice(instance.EnumeratePhysicalDevices().at(0), dld),
                 VK_NULL_HANDLE, dld},
          rasterizer{window,  system.GPU(), system.Host1x().MemoryManager(), device, allocator,
                     tracker, scheduler} {}

    void Composite(std::span<const Tegra::FramebufferConfig>) override {}
    std::vector<u8> GetAppletCaptureBuffer() override {
        return {};
    }
    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &rasterizer;
    }
    [[nodiscard]] std::string GetDeviceVendor() const override {
        return "Test";
    }

    std::shared_ptr<Common::DynamicLibrary> library;
    Vulkan::vk::InstanceDispatch dld;
    Vulkan::vk::Instance instance;
    Vulkan::Device device;
    Vulkan::MemoryAllocator allocator{device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{device, tracker};
    Vulkan::RasterizerVulkan rasterizer;
};

/// Copies a word of the guest's heap to another one with a dispatch, in place of a game's GPU work.
/// Or the first texel of each layer of a texture there, which is uploaded by layer.
class GpuReader {
public:
    static constexpr DAddr DEVICE = 0x10000000;
    static constexpr GPUVAddr GPU_BASE = 0x100000;
    static constexpr u64 MAPPED = 0x50000;
    static constexpr u64 PROGRAM = 0x20000;
    static constexpr u64 CONSTANTS = 0x30000;
    static constexpr u64 HEADERS = 0x40000;
    static constexpr u64 TEXTURE = 0x200000;
    /// Two layers of this size are exactly TextureCache::PlainArrayUploadMinSize, the least that is
    /// uploaded by layer.
    static constexpr u32 TEXTURE_SIZE = 2048;
    static constexpr u64 LAYER = u64{TEXTURE_SIZE} * TEXTURE_SIZE * sizeof(u32);
    using Words = std::array<u32, 2>;

    GpuReader(Core::System& system_, Kernel::KProcess& process, u64 result_, bool layers_)
        : system{system_}, memory{process.GetMemory()},
          device_memory{system.Host1x().MemoryManager()},
          mapped{layers_ ? TEXTURE + 2 * LAYER : MAPPED}, written{layers_ ? TEXTURE + LAYER : 0},
          result{result_}, layers{layers_} {
        Kernel::KProcessAddress start{};
        auto& page_table = process.GetPageTable();
        const u64 heap_size = Common::AlignUp(mapped, 0x200000);
        if (page_table.SetMaxHeapSize(heap_size).IsError() ||
            page_table.SetHeapSize(&start, heap_size).IsError()) {
            throw std::runtime_error{"Cannot make the guest's heap"};
        }
        heap = GetInteger(start);
        auto owned = std::make_unique<SurfacelessRenderer>(system, window);
        renderer = owned.get();
        system.GPU().BindRenderer(std::move(owned));
        asid = device_memory.RegisterProcess(&memory);
        device_memory.Map(DEVICE, heap, mapped, asid);
        gpu_memory =
            std::make_shared<Tegra::MemoryManager>(system, device_memory, 32, 1ULL << 31, 16);
        gpu_memory->BindRasterizer(&renderer->rasterizer);
        gpu_memory->Map(GPU_BASE, DEVICE, mapped, Tegra::PTEKind::PITCH, true);
        channel.memory_manager = gpu_memory.get();
        channel.Init(system, 0);
        channel.BindRasterizer(&renderer->rasterizer);
        renderer->rasterizer.InitializeChannel(channel);
        renderer->rasterizer.BindChannel(channel);

        // result = source, with both addresses in constant buffer 0, where NVN keeps them
        constexpr std::array<u64, 12> copy{
            0x001f8000fc0007e0ULL,                          // sched
            0x4c10800000070200ULL | (u64{0x310 / 4} << 20), // IADD R0.CC, R2, c[0][0x310]
            0x4c1008000007ff01ULL | (u64{0x314 / 4} << 20), // IADD.X R1, RZ, c[0][0x314]
            0x4c10800000070204ULL | (u64{0x320 / 4} << 20), // IADD R4.CC, R2, c[0][0x320]
            0x001f8000fc0007e0ULL,
            0x4c1008000007ff05ULL | (u64{0x324 / 4} << 20), // IADD.X R5, RZ, c[0][0x324]
            0xeed4200000070003ULL,                          // LDG.E R3, [R0]
            0xeedc200000070403ULL,                          // STG.E [R4], R3
            0x001f8000fc0007e0ULL,
            0xe30000000007000fULL, // EXIT
            0xe2400fffff87000fULL, // BRA itself, the program's end
            0x50b0000000070f00ULL, // NOP
        };
        // result = texture[0][0][0], result + 4 = texture[1][0][0]
        constexpr auto constant = [](u64 reg, u64 offset) { // MOV reg, c[0][offset]
            return 0x4c98078000070000ULL | (offset / 4 << 20) | reg;
        };
        constexpr auto fetch = [](u64 reg) { // TLD.LZ reg, [R8, R9, R10], c[0][0x338], 2D array
            return 0xdc380000bff70800ULL | (u64{0x338 / 4} << 36) | reg;
        };
        constexpr std::array<u64, 20> copy_layers{
            0x001f8000fc0007e0ULL, // sched
            constant(4, 0x320),
            constant(5, 0x324),
            constant(8, 0x330),
            0x001f8000fc0007e0ULL,
            constant(9, 0x330),
            constant(10, 0x330),
            fetch(6),
            0x001f8000fc0007e0ULL,
            constant(8, 0x334),
            fetch(7),
            0xeedc200000070406ULL, // STG.E [R4], R6
            0x001f8000fc0007e0ULL,
            0xeedc200000470407ULL, // STG.E [R4 + 4], R7
            0xe30000000007000fULL, // EXIT
            0xe2400fffff87000fULL, // BRA itself
            0x001f8000fc0007e0ULL,
            0x50b0000000070f00ULL, // NOP
            0x50b0000000070f00ULL,
            0x50b0000000070f00ULL,
        };
        if (layers) {
            memory.WriteBlock(heap + PROGRAM, copy_layers.data(), sizeof(copy_layers));
        } else {
            memory.WriteBlock(heap + PROGRAM, copy.data(), sizeof(copy));
        }
        const auto pointer = [&](u64 at, u64 offset) {
            const GPUVAddr address = GPU_BASE + offset;
            const std::array<u32, 4> words{static_cast<u32>(address),
                                           static_cast<u32>(address >> 32), 0x10, 0};
            memory.WriteBlock(heap + CONSTANTS + at, words.data(), sizeof(words));
        };
        pointer(0x310, 0);
        pointer(0x320, result);
        const std::array<u32, 3> texel_and_handle{0, 1, 1};
        memory.WriteBlock(heap + CONSTANTS + 0x330, texel_and_handle.data(),
                          sizeof(texel_and_handle));
        Tegra::Texture::TICEntry header{};
        header.address_low = static_cast<u32>(GPU_BASE + TEXTURE);
        header.format.Assign(Tegra::Texture::TextureFormat::R32);
        header.r_type.Assign(Tegra::Texture::ComponentType::UINT);
        header.g_type.Assign(Tegra::Texture::ComponentType::UINT);
        header.b_type.Assign(Tegra::Texture::ComponentType::UINT);
        header.a_type.Assign(Tegra::Texture::ComponentType::UINT);
        header.x_source.Assign(Tegra::Texture::SwizzleSource::R);
        header.texture_type.Assign(Tegra::Texture::TextureType::Texture2DArray);
        header.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
        header.block_height.Assign(4);
        header.width_minus_one.Assign(TEXTURE_SIZE - 1);
        header.height_minus_1.Assign(TEXTURE_SIZE - 1);
        header.depth_minus_1.Assign(1);
        memory.WriteBlock(heap + HEADERS + sizeof(header), &header, sizeof(header));
    }
    ~GpuReader() {
        renderer->scheduler.Finish();
        renderer->rasterizer.ReleaseChannel(channel.bind_id);
        device_memory.Unmap(DEVICE, mapped);
        device_memory.UnregisterProcess(asid);
    }

    /// The words that the GPU found: of each layer, or twice the only one
    Words Read() {
        Dispatch();
        renderer->rasterizer.FlushRegion(DEVICE + result, sizeof(Words));
        Words words{};
        std::memcpy(words.data(), memory.GetPointerSilent(heap + result), sizeof(words));
        if (!layers) {
            words[1] = words[0];
        }
        return words;
    }
    /// Leaves the result only on the GPU.
    void Dispatch() {
        auto& compute = channel.payload->kepler_compute;
        compute.regs.code_loc.address_high = 0;
        compute.regs.code_loc.address_low = static_cast<u32>(GPU_BASE + PROGRAM);
        compute.regs.tic.address_low = static_cast<u32>(GPU_BASE + HEADERS);
        compute.regs.tic.limit = 1;
        compute.regs.tex_cb_index = 0;
        auto& launch = compute.launch_description;
        launch.program_start = 0;
        launch.grid_dim_x.Assign(1);
        launch.grid_dim_y.Assign(1);
        launch.grid_dim_z.Assign(1);
        launch.block_dim_x.Assign(1);
        launch.block_dim_y.Assign(1);
        launch.block_dim_z.Assign(1);
        launch.const_buffer_enable_mask.Assign(1);
        launch.const_buffer_config[0].address_low = static_cast<u32>(GPU_BASE + CONSTANTS);
        launch.const_buffer_config[0].address_high.Assign(0);
        launch.const_buffer_config[0].size.Assign(0x1000);
        renderer->rasterizer.DispatchCompute();
    }
    bool Cached() const {
        return device_memory.IsRangeCached(DEVICE + written, sizeof(u32));
    }

    /// Whether the texture is uploaded by layer: a write then leaves its other layer watched.
    bool UploadsByLayer() const {
        return device_memory.IsRangeCached(DEVICE + TEXTURE, sizeof(u32));
    }
    /// The last page of the layer that the guest writes first
    bool LayerEndCached() const {
        return device_memory.IsRangeCached(DEVICE + written + LAYER - sizeof(u32), sizeof(u32));
    }

    /// Whether the caches stop watching a page that just faulted, and the one after it, when they
    /// drop what they have there.
    bool ForgetsAfterFault() {
        memory.InvalidateNCE(heap + written, ARM_GUEST_PAGE_SIZE);
        renderer->rasterizer.UnmapMemory(DEVICE, mapped);
        return !Cached() &&
               !device_memory.IsRangeCached(DEVICE + written + ARM_GUEST_PAGE_SIZE, sizeof(u32));
    }

    Core::System& system;
    Core::Memory::Memory& memory;
    Tegra::MaxwellDeviceMemoryManager& device_memory;
    HeadlessWindow window;
    SurfacelessRenderer* renderer{};
    Core::Asid asid{};
    std::shared_ptr<Tegra::MemoryManager> gpu_memory;
    Tegra::Control::ChannelState channel{0};
    u64 heap{};
    u64 mapped;  ///< Of the heap, for the GPU
    u64 written; ///< Where the guest writes first
    u64 result;
    bool layers;
};

/// Each value that the guest writes has to reach the GPU.
bool CheckTrackedWrites(GpuReader& gpu, Core::Memory::Memory& memory, u64 report_address) {
    const auto* const report = memory.GetPointerSilent(report_address);
    const auto word = [&](u32 offset) {
        return std::atomic_ref{*reinterpret_cast<u32*>(const_cast<u8*>(report) + offset)};
    };
    bool right = true;
    for (u32 round = 1; round <= ARM_GUEST_TRACKED_ROUNDS; ++round) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (word(ARM_GUEST_TRACKED_WRITTEN).load(std::memory_order_acquire) != round) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::fprintf(stderr, "The guest's write %u didn't end\n", round);
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        // A page that still counts as watched isn't protected again: the next write goes unseen.
        const bool watched = gpu.Cached();
        // A fault gives back the whole layer, which is uploaded whole and then watched again.
        const bool layer_end_watched = gpu.layers && gpu.LayerEndCached();
        const auto found = gpu.Read();
        if (gpu.layers && (layer_end_watched || !gpu.LayerEndCached())) {
            std::fprintf(stderr,
                         "Write %u: the layer's end was watched after it: %d, and after "
                         "the GPU's read: %d\n",
                         round, layer_end_watched, gpu.LayerEndCached());
            right = false;
        }
        if (found != GpuReader::Words{round, round} || watched) {
            std::fprintf(stderr, "Write %u: the GPU found %u and %u, page watched after it: %d\n",
                         round, found[0], found[1], watched);
            right = false;
        }
        // The next write finds the GPU's own on the page, if they share it.
        gpu.Dispatch();
        if (round == ARM_GUEST_TRACKED_ROUNDS && !gpu.ForgetsAfterFault()) {
            std::fputs("A page is still watched after its last cache let it go\n", stderr);
            right = false;
        }
        word(ARM_GUEST_TRACKED_TAKEN).store(round, std::memory_order_release);
    }
    return right;
}

int RunGuest(Core::System& system, const fs::path& image, std::string_view backend, u32 mode,
             u64 expected_frequency, u64 tracked_result = 0, bool tracked_layers = false) {
    const bool nce = backend == "nce";
#ifdef HAS_HYPERVISOR
    const bool hvf = backend == "hvf";
    const bool hvf_fallback = backend == "hvf-fallback";
#endif
    const bool expect_fault = mode == ARM_GUEST_FAULT || mode == ARM_GUEST_PERMISSION_FAULT ||
                              mode == ARM_GUEST_EXECUTE_FAULT || mode == ARM_GUEST_REVOKE_FAULT;
    auto cpu_backend = nce ? Settings::CpuBackend::Nce : Settings::CpuBackend::Dynarmic;
#ifdef HAS_HYPERVISOR
    if (hvf || hvf_fallback) {
        cpu_backend = Settings::CpuBackend::Hypervisor;
    }
#endif
    Settings::values.cpu_backend.SetValue(cpu_backend);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    HeadlessWindow window;
    std::promise<ExitThread> exited;
    auto completion = exited.get_future();
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    const auto result = system.Load(window, image.string(), params);
    if (result != Core::SystemResultStatus::Success) {
        std::fprintf(stderr, "Failed to load synthetic NRO: %u\n", static_cast<u32>(result));
        return EXIT_FAILURE;
    }
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        system.RegisterExitCallback({});
    };

    auto* const process = system.Kernel().ApplicationProcess();
    if (process == nullptr || !process->IsApplication()) {
        std::fputs("NRO did not load as an application process\n", stderr);
        return EXIT_FAILURE;
    }
#ifdef HAS_NCE
    const bool has_native_trampolines = !process->GetPostHandlers().empty();
#else
    constexpr bool has_native_trampolines = false;
#endif
    if (Settings::IsNceEnabled() != nce || has_native_trampolines != nce) {
        std::fprintf(stderr, "NRO loader did not select %s\n", backend.data());
        return EXIT_FAILURE;
    }
    auto& memory = process->GetMemory();
    bool tracked_writes_right = true;
#ifdef HAS_HYPERVISOR
    if (static_cast<bool>(memory.GetHypervisor()) != hvf) {
        std::fprintf(stderr, "Guest did not select the expected backend: %s\n", backend.data());
        return EXIT_FAILURE;
    }
#endif
    const auto data = process->GetEntryPoint() + ARM_GUEST_DATA_OFFSET;
    const u64 report_address = GetInteger(data);
    if (mode == ARM_GUEST_EXECUTE_FAULT) {
        memory.Write32(report_address + ARM_GUEST_PAGE_SIZE, 0xD65F03C0);
    }
#ifdef HAS_HYPERVISOR
    if (hvf && mode == ARM_GUEST_PERMISSION_FAULT) {
        memory.RasterizerMarkRegionCached(report_address - ARM_GUEST_PAGE_SIZE,
                                          ARM_GUEST_PAGE_SIZE, true);
    }
    if (hvf && mode == ARM_GUEST_IGNORED_FAULT) {
        memory.RasterizerMarkRegionCached(report_address + ARM_GUEST_PAGE_SIZE,
                                          ARM_GUEST_PAGE_SIZE, true);
    }
#endif
    if (mode == ARM_GUEST_CHECKS_NATIVE) {
        const u64 tracked_data = report_address + ARM_GUEST_PAGE_SIZE;
        const u64 tracked_rodata = report_address - ARM_GUEST_PAGE_SIZE;
        const auto release_trap = [&](u64 address) {
            memory.RasterizerMarkRegionCached(address, ARM_GUEST_PAGE_SIZE, true);
            memory.RasterizerMarkRegionCached(address, ARM_GUEST_PAGE_SIZE, false);
        };
        release_trap(tracked_data);
        release_trap(tracked_rodata);
        const auto first = memory.RecoverNceAccess(tracked_data, true, std::nullopt);
        if (!first || !memory.RecoverNceAccess(tracked_rodata, false, std::nullopt) ||
            memory.RecoverNceAccess(tracked_data, true, first) ||
            memory.RecoverNceAccess(tracked_rodata, true, std::nullopt) ||
            memory.RecoverNceAccess(report_address, true, std::nullopt)) {
            std::fputs("NCE did not handle a cleared cache trap with the base permissions\n",
                       stderr);
            return EXIT_FAILURE;
        }
        release_trap(tracked_data);
        if (!memory.RecoverNceAccess(tracked_data, true, first)) {
            std::fputs("NCE rejected a newly cleared cache trap at the same address\n", stderr);
            return EXIT_FAILURE;
        }
    }
    std::optional<GpuReader> gpu_reader;
    if (mode == ARM_GUEST_TRACKED_WRITES) {
        gpu_reader.emplace(system, *process, tracked_result, tracked_layers);
        // As NCE on Android recovers, and as the others begin
        gpu_reader->Read();
        const bool watched = gpu_reader->Cached();
        if (!watched ||
            !memory.InvalidateNCE(gpu_reader->heap + gpu_reader->written, ARM_GUEST_PAGE_SIZE) ||
            gpu_reader->Cached()) {
            std::fprintf(stderr, "A page that faulted is still watched (watched before: %d)\n",
                         watched);
            tracked_writes_right = false;
        }
        if (tracked_layers && !gpu_reader->UploadsByLayer()) {
            std::fputs("The texture isn't uploaded by layer: this doesn't test it\n", stderr);
            tracked_writes_right = false;
        }
        gpu_reader->Read();
        memory.Write64(report_address + ARM_GUEST_TRACKED_ADDRESS,
                       gpu_reader->heap + gpu_reader->written);
        // The other layer, before the GPU takes the first one's write
        memory.Write64(report_address + ARM_GUEST_TRACKED_SECOND,
                       gpu_reader->heap + (tracked_layers ? GpuReader::TEXTURE : 0));
    }
    memory.Write32(report_address + ARM_GUEST_MODE, mode);
    const auto fault_worker_suspended = [&] {
        const auto handle = memory.Read32(report_address + ARM_GUEST_HANDLE_A);
        auto fault_thread =
            process->GetHandleTable().GetObject<Kernel::KThread>(system.Kernel(), handle);
        return fault_thread.IsNotNull() &&
               True(fault_thread->GetRawState() & Kernel::ThreadState::DebugSuspended);
    };
    system.RegisterExitCallback([&] {
        auto& thread = Kernel::GetCurrentThread(system.Kernel());
        exited.set_value({thread.GetThreadId(), thread.GetNativeExecutionParameters().tpidr_el0,
                          expect_fault && fault_worker_suspended()});
    });
    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();

    if (mode == ARM_GUEST_REVOKE_FAULT) {
        auto* report = reinterpret_cast<u32*>(memory.GetPointer(data));
        Common::AtomicRef<u32> entered{report[ARM_GUEST_FAULT_ENTERED / sizeof(u32)]};
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (entered.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        if (entered.load(std::memory_order_acquire) == 0) {
            std::fputs("The synthetic worker did not warm its mapping\n", stderr);
            return EXIT_FAILURE;
        }
        const Result revoked = process->GetPageTable().SetMemoryPermission(
            data + ARM_GUEST_PAGE_SIZE, ARM_GUEST_PAGE_SIZE, Kernel::Svc::MemoryPermission::None);
        if (revoked.IsError()) {
            std::fprintf(stderr, "Could not revoke the synthetic worker's mapping: %#x\n",
                         revoked.raw);
            return EXIT_FAILURE;
        }
        Common::AtomicRef<u32>{report[ARM_GUEST_REVOKE_READY / sizeof(u32)]}.store(
            1, std::memory_order_release);
        const auto fault_deadline = std::chrono::steady_clock::now() + 5s;
        while (!fault_worker_suspended() && std::chrono::steady_clock::now() < fault_deadline) {
            std::this_thread::sleep_for(1ms);
        }
        if (!fault_worker_suspended()) {
            std::fputs("The worker continued after revoking its warm mapping\n", stderr);
            return EXIT_FAILURE;
        }
        Common::AtomicRef<u32>{report[ARM_GUEST_REVOKE_FINISHED / sizeof(u32)]}.store(
            1, std::memory_order_release);
    }

    if (gpu_reader) {
        tracked_writes_right &= CheckTrackedWrites(*gpu_reader, memory, report_address);
    }
    if (completion.wait_for(15s) != std::future_status::ready) {
        std::fprintf(stderr, "%s guest timed out before ExitProcess\n", backend.data());
        return EXIT_FAILURE;
    }
    const auto thread = completion.get();
    GuestReport report{};
    if (!memory.ReadBlock(data, &report, sizeof(report)) || report.stage != ARM_GUEST_PASS) {
        std::fprintf(stderr, "%s guest failed at %s\n", backend.data(), StageName(report.stage));
        return EXIT_FAILURE;
    }
    if (!tracked_writes_right) {
        return EXIT_FAILURE;
    }
    if (report.thread_id != thread.thread_id ||
        thread.native_tls != (nce ? ARM_GUEST_TLS_MARKER : 0)) {
        std::fprintf(stderr, "%s guest did not return through the expected backend and thread\n",
                     backend.data());
        return EXIT_FAILURE;
    }
    if (expect_fault) {
        const u32 entered = memory.Read32(report_address + ARM_GUEST_FAULT_ENTERED);
        const u32 continued = memory.Read32(report_address + ARM_GUEST_FAULT_CONTINUED);
        const u32 ro_read_done = memory.Read32(report_address + ARM_GUEST_RO_READ_DONE);
        if (!thread.fault_thread_suspended || entered != 1 || continued != 0 ||
            (mode == ARM_GUEST_PERMISSION_FAULT && ro_read_done != 1)) {
            std::fprintf(stderr,
                         "Native fault worker: suspended=%d, entered=%u, continued=%u, read=%u\n",
                         thread.fault_thread_suspended, entered, continued, ro_read_done);
            return EXIT_FAILURE;
        }
    }
    if (mode == ARM_GUEST_IGNORED_FAULT) {
        const u32 written = memory.Read32(report_address + ARM_GUEST_PAGE_SIZE);
        const u32 continued = memory.Read32(report_address + ARM_GUEST_FAULT_CONTINUED);
        if (written != ARM_GUEST_IGNORED_VALUE || continued != 1) {
            std::fprintf(stderr, "Tracked write read back %#x, continued=%u\n", written, continued);
            return EXIT_FAILURE;
        }
    }
    if (!expect_fault && report.frequency != expected_frequency) {
        std::fprintf(stderr, "%s guest returned an unexpected counter frequency: %llu\n",
                     backend.data(), static_cast<unsigned long long>(report.frequency));
        return EXIT_FAILURE;
    }
    if (mode == ARM_GUEST_BENCHMARK) {
        if (report.compute_ticks == 0 || report.svc_ticks == 0) {
            std::fputs("Guest benchmark returned an empty interval\n", stderr);
            return EXIT_FAILURE;
        }
        const double ns_per_tick = 1e9 / static_cast<double>(report.frequency);
        std::printf("%s compute %.3f ns/iteration, GetSystemTick %.3f ns/round trip\n",
                    backend.data(),
                    static_cast<double>(report.compute_ticks) * ns_per_tick /
                        ARM_GUEST_COMPUTE_ITERATIONS,
                    static_cast<double>(report.svc_ticks) * ns_per_tick / ARM_GUEST_SVC_ITERATIONS);
    } else {
        std::printf("%s guest passed%s\n", backend.data(),
                    mode == ARM_GUEST_FAULT              ? " unmapped load halt"
                    : mode == ARM_GUEST_PERMISSION_FAULT ? " read-only store halt"
                    : mode == ARM_GUEST_EXECUTE_FAULT    ? " non-executable page halt"
                    : mode == ARM_GUEST_REVOKE_FAULT     ? " revoked warm mapping halt"
                    : mode == ARM_GUEST_IGNORED_FAULT
                        ? " tracked write and unmapped access fallback"
                    : mode == ARM_GUEST_TRACKED_WRITES ? " writes to a page the GPU reads"
                                                       : "");
    }
    return EXIT_SUCCESS;
}

} // namespace

int main(int argc, char** argv) try {
    const std::string_view backend = argc > 1 ? argv[1] : "";
    const std::string_view option = argc > 2 ? argv[2] : "";
    const bool hvf_fault = backend == "hvf" && (option == "--execute-fault" || option == "--revoke-fault");
    const bool hvf_ignored = backend == "hvf" && option == "--ignored-fault";
    const bool fault_option = option == "--fault" || option == "--permission-fault" || hvf_fault;
    const bool nx2_clock = option == "--nx2-clock";
    // The second one's result is on the page that the guest writes.
    const bool tracked_shared = option == "--tracked-writes-shared-page";
    const bool tracked_layers = option == "--tracked-writes-layers";
    const bool tracked = option == "--tracked-writes" || tracked_shared || tracked_layers;
#ifdef HAS_HYPERVISOR
    const bool native = backend == "hvf";
    const bool fallback = backend == "hvf-fallback";
    const bool relaunch = native && option == "--relaunch";
    constexpr long host_page_size = 16384;
#else
    const bool native = backend == "nce";
    const bool fallback = false;
    constexpr bool relaunch = false;
    constexpr long host_page_size = ARM_GUEST_PAGE_SIZE;
#endif
    if (argc > 3 || (!native && !fallback && backend != "dynarmic") ||
        (!option.empty() && option != "--benchmark" && !nx2_clock && !relaunch &&
         !(fault_option && native) && !(tracked && native) && !hvf_ignored)) {
        std::fputs("Usage: arm_cpu_guest_tests BACKEND "
                   "[--benchmark|--nx2-clock|--fault|--permission-fault|--execute-fault|"
                   "--revoke-fault|--ignored-fault|--relaunch|--tracked-writes|"
                   "--tracked-writes-shared-page|--tracked-writes-layers]\n",
                   stderr);
        return EXIT_FAILURE;
    }
    const u64 expected_frequency =
        nx2_clock ? Common::WallClock::Switch2CNTFRQ : Common::WallClock::CNTFRQ;
    const auto frequency = std::to_string(expected_frequency);
    if (setenv("EDEN_NX2_CNTFRQ", frequency.c_str(), 1) != 0) {
        std::perror("Setting the synthetic guest counter frequency");
        return EXIT_FAILURE;
    }
    if (sysconf(_SC_PAGESIZE) != host_page_size) {
        std::fprintf(stderr, "ARM64 guest tests require %ld-byte host pages\n", host_page_size);
        return EXIT_FAILURE;
    }

    auto scratch_template =
        fs::absolute(fs::temp_directory_path() / "lichii-arm-cpu-XXXXXX").string();
    if (mkdtemp(scratch_template.data()) == nullptr) {
        std::perror("mkdtemp");
        return EXIT_FAILURE;
    }
    const fs::path old_directory = fs::current_path();
    const fs::path scratch_dir{scratch_template};
    SCOPE_EXIT {
        std::error_code error;
        fs::current_path(old_directory, error);
        fs::remove_all(scratch_dir, error);
    };
    fs::current_path(scratch_dir);
    fs::create_directory(PORTABLE_DIR);
    if (Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) !=
        fs::current_path() / PORTABLE_DIR / NAND_DIR) {
        throw std::runtime_error{"Guest system did not select the scratch profile"};
    }

    const fs::path image = scratch_dir / "synthetic.nro";
    std::ofstream output{image, std::ios::binary};
    output.write(arm_cpu_guest_begin, sizeof(arm_cpu_guest_begin));
    output.close();
    if (!output) {
        throw std::runtime_error{"Cannot write the synthetic NRO"};
    }

    Common::Log::Initialize();
    Common::Log::SetColorConsoleBackendEnabled(true);
    Common::Log::Start();
    SCOPE_EXIT {
        Common::Log::Stop();
    };
    const u32 mode = option == "--benchmark"          ? ARM_GUEST_BENCHMARK
                     : option == "--fault"            ? ARM_GUEST_FAULT
                     : option == "--permission-fault" ? ARM_GUEST_PERMISSION_FAULT
                     : option == "--execute-fault"    ? ARM_GUEST_EXECUTE_FAULT
                     : option == "--revoke-fault"     ? ARM_GUEST_REVOKE_FAULT
                     : option == "--ignored-fault"    ? ARM_GUEST_IGNORED_FAULT
                     : tracked                        ? ARM_GUEST_TRACKED_WRITES
                     : native                         ? ARM_GUEST_CHECKS_NATIVE
                                                      : ARM_GUEST_CHECKS;
    Settings::values.use_multi_core.SetValue(true);
    // The fault cases check the halt a backend reports for an access it cannot recover. The
    // memory-abort fallback turns such an access into a skipped instruction instead, so they run
    // with it off; the ignored-fault case runs with the default.
    if (fault_option) {
        Settings::values.cpuopt_ignore_memory_aborts.SetValue(false);
    }
    Settings::values.memory_layout_mode.SetValue(Settings::MemoryLayout::Memory_4Gb);
    Core::System system;
    if (!system.Initialize()) {
        std::fputs("Failed to initialize the guest system\n", stderr);
        return EXIT_FAILURE;
    }
    if (tracked && !HasVulkan()) {
        std::fputs("No Vulkan device\n", stderr);
        return EXIT_SKIPPED;
    }
    Settings::values.use_asynchronous_shaders.SetValue(false);
    const int status = RunGuest(system, image, backend, mode, expected_frequency,
                                tracked_shared ? 0x800 : 0x10000, tracked_layers);
    if (status == EXIT_SUCCESS && relaunch) {
        return RunGuest(system, image, backend, mode, expected_frequency);
    }
    return status;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return EXIT_FAILURE;
}
