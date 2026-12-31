// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "common/literals.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "shader_recompiler/vtx/shader_info.h"
#include "video_core/nvn/guest_memory.h"
#include "video_core/nvn/record.h"
#include "video_core/nvn/shader/nvn_program_map.h"
#include "video_core/nvn/sink.h"
#include "video_core/nvn/state_layouts.h"
#include "video_core/renderer_vulkan/nvn/nvn_context.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"
#include "video_core/renderer_vulkan/nvn/nvn_texture_layout.h"
#include "video_core/renderer_vulkan/nvn/nvn_viewport.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "tests/nvn/ampere_exec.h"
#include "tests/nvn/vulkan_fixture.h"

namespace {

namespace VC = VideoCommon::Nvn;
using namespace Common::Literals;
using namespace std::chrono_literals;
using NvnTest::HeadlessVulkan;

class FakeMemory final : public VC::GuestMemory {
public:
    u8* Add(u64 va, size_t size, size_t alignment = 4096) {
        Region region;
        region.base = va;
        region.size = size;
        region.raw.resize(size + alignment);
        const auto raw = reinterpret_cast<uintptr_t>(region.raw.data());
        region.data = reinterpret_cast<u8*>((raw + alignment - 1) / alignment * alignment);
        std::memset(region.data, 0, size);
        regions.push_back(std::move(region));
        return regions.back().data;
    }
    bool Read(u64 va, void* dst, size_t size) override {
        const u8* source = Find(va, size);
        if (!source) {
            return false;
        }
        std::memcpy(dst, source, size);
        return true;
    }
    bool Write(u64 va, const void* src, size_t size) override {
        u8* target = Find(va, size);
        if (!target) {
            return false;
        }
        std::memcpy(target, src, size);
        return true;
    }
    u8* Pointer(u64 va) override {
        return Find(va, 1);
    }
    u8* GetSpan(u64 va, size_t size) override {
        return Find(va, size);
    }
    u64 Track(u64 va, u64) override {
        return track_writes ? va : 0;
    }
    bool track_writes{};

private:
    struct Region {
        u64 base{};
        size_t size{};
        std::vector<u8> raw;
        u8* data{};
    };
    u8* Find(u64 va, size_t size) {
        for (Region& region : regions) {
            if (va >= region.base && va - region.base <= region.size &&
                size <= region.size - (va - region.base)) {
                return region.data + (va - region.base);
            }
        }
        return nullptr;
    }
    std::vector<Region> regions;
};

template <typename T>
void Push(std::vector<u64>& list, VC::Op op, const T& prefix, std::span<const u8> extra = {},
          u16 flags = 0) {
    const size_t bytes = sizeof(T) + extra.size();
    const size_t words = 1 + (bytes + 7) / 8;
    const size_t at = list.size();
    list.resize(at + words, 0);
    auto* header = reinterpret_cast<VC::RecordHeader*>(&list[at]);
    header->op = static_cast<u16>(op);
    header->flags = flags;
    header->size = static_cast<u32>(words * 8);
    auto* payload = reinterpret_cast<u8*>(&list[at + 1]);
    std::memcpy(payload, &prefix, sizeof(T));
    if (!extra.empty()) {
        std::memcpy(payload + sizeof(T), extra.data(), extra.size());
    }
}

void PushEnd(std::vector<u64>& list) {
    const size_t at = list.size();
    list.resize(at + 1, 0);
    auto* header = reinterpret_cast<VC::RecordHeader*>(&list[at]);
    header->op = static_cast<u16>(VC::Op::End);
    header->size = 8;
}

template <typename T>
std::span<const u8> Bytes(const T& value) {
    return {reinterpret_cast<const u8*>(&value), sizeof(T)};
}

VC::Submission MakeSubmission(u64 seq, std::vector<u64> list, std::vector<u64> retained) {
    VC::Submission submission{};
    submission.seq = seq;
    submission.queue = 0;
    submission.lists.push_back(std::move(list));
    submission.retained_serials = std::move(retained);
    return submission;
}

constexpr u64 POOL_CPU_NO_ACCESS = 1;
constexpr u64 POOL_CPU_CACHED = 4;
constexpr u64 TEXTURE_POOL_VA = 0x1000'0000;
constexpr u64 BUFFER_POOL_VA = 0x2000'0000;
constexpr u32 TEX_SIZE = 64;

VC::TextureDesc MakeTexture(u64 serial, s32 format, u64 pool_offset) {
    VC::TextureDesc desc{};
    desc.target = 1;
    desc.format = format;
    desc.width = TEX_SIZE;
    desc.height = TEX_SIZE;
    desc.depth = 1;
    desc.levels = 1;
    desc.serial = serial;
    desc.pool_serial = 1;
    desc.pool_offset = pool_offset;
    return desc;
}

VC::RenderTargetRef Target(u64 serial) {
    VC::RenderTargetRef ref{};
    ref.texture = {.serial = serial, .level = 0, .layer = 0};
    return ref;
}

void SetTargets(std::vector<u64>& list, std::vector<VC::RenderTargetRef> colors,
                std::optional<VC::RenderTargetRef> depth = std::nullopt) {
    std::vector<VC::RenderTargetRef> all = colors;
    if (depth) {
        all.push_back(*depth);
    }
    Push(list, VC::Op::SetRenderTargets,
         VC::SetRenderTargetsPayload{static_cast<u32>(colors.size()), depth ? 1u : 0u},
         {reinterpret_cast<const u8*>(all.data()), all.size() * sizeof(VC::RenderTargetRef)});
}

void ClearColor(std::vector<u64>& list, std::array<float, 4> color, u32 mask = 0xF) {
    VC::ClearColorPayload clear{};
    clear.index = 0;
    clear.mask = mask;
    std::memcpy(clear.color, color.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearColor, clear);
}

void CopyToBuffer(std::vector<u64>& list, u64 texture, u64 buffer) {
    VC::CopyBufferTexturePayload copy{};
    copy.buffer = buffer;
    copy.texture = {.serial = texture, .level = 0, .layer = 0};
    copy.region = {0, 0, 0, TEX_SIZE, TEX_SIZE, 1};
    Push(list, VC::Op::CopyTextureToBuffer, copy);
}

struct Rig {
    explicit Rig(HeadlessVulkan& vulkan, const Vulkan::Nvn::ContextOptions& options = {})
        : context(*vulkan.device, vulkan.submit_mutex, nullptr, options) {
        texture_bytes = memory.Add(TEXTURE_POOL_VA, 1_MiB);
        readback = memory.Add(BUFFER_POOL_VA, 1_MiB);
        std::memset(readback, 0xCD, 1_MiB);
        context.SetGuestMemory(&memory);
        context.CreatePool({.serial = 1, .guest_address = TEXTURE_POOL_VA, .size = 1_MiB,
                            .flags = POOL_CPU_NO_ACCESS});
        context.CreatePool({.serial = 2, .guest_address = BUFFER_POOL_VA, .size = 1_MiB,
                            .flags = POOL_CPU_CACHED});
    }

    void Run(std::vector<u64> list, std::vector<u64> retained) {
        PushEnd(list);
        context.Submit(MakeSubmission(++seq, std::move(list), std::move(retained)));
        REQUIRE(context.Wait(seq, 20s));
    }

    FakeMemory memory;
    Vulkan::Nvn::Context context;
    u8* texture_bytes{};
    u8* readback{};
    u64 seq{};
};

std::array<u8, 4> Texel(const u8* readback, u32 base, u32 x, u32 y) {
    const u8* p = readback + base + (y * TEX_SIZE + x) * 4;
    return {p[0], p[1], p[2], p[3]};
}

bool Near(u8 value, int expected) {
    return std::abs(int(value) - expected) <= 1;
}

}

TEST_CASE("NVN pool uploads follow remapped middle pages", "[nvn][guest-span]") {
    constexpr size_t page = 4096;
    struct SplitMemory final : VC::GuestMemory {
        std::array<u8, 4 * page> bytes{};

        u8* Pointer(u64 va) override {
            constexpr std::array order{0, 2, 1, 3};
            const u64 offset = va - BUFFER_POOL_VA;
            return offset < bytes.size() ? bytes.data() + order[offset / page] * page + offset % page
                                         : nullptr;
        }
        bool Read(u64 va, void* dst, size_t size) override {
            for (size_t i = 0; i < size; ++i) {
                const u8* src = Pointer(va + i);
                if (!src) {
                    return false;
                }
                static_cast<u8*>(dst)[i] = *src;
            }
            return true;
        }
        bool Write(u64, const void*, size_t) override {
            return false;
        }
    } memory;
    for (size_t i = 0; i < 4; ++i) {
        memory.bytes[i * page] = static_cast<u8>(10 + i);
    }

    auto vulkan = std::make_unique<HeadlessVulkan>();
    FakeMemory linear;
    u8* const host = linear.Add(BUFFER_POOL_VA, memory.bytes.size());
    using Impl = Vulkan::Nvn::Context::Impl;
    auto impl = std::make_unique<Impl>(*vulkan->device, vulkan->submit_mutex, nullptr,
                                       Vulkan::Nvn::ContextOptions{});
    impl->guest = &linear;
    CHECK(impl->GuestPointer(BUFFER_POOL_VA + 1, memory.bytes.size() - 1) == host + 1);
    CHECK(impl->GuestPointer(BUFFER_POOL_VA, 0) == nullptr);
    impl->guest = &memory;
    Vulkan::Nvn::Pool pool;
    pool.address = BUFFER_POOL_VA;
    pool.size = memory.bytes.size();
    pool.buffer = impl->CreateHostBuffer(pool.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                         Vulkan::MemoryUsage::Download);
    const Impl::PoolUpload ranges[] = {{&pool, 0, pool.size}};
    REQUIRE(impl->UploadPoolRanges(ranges, false));
    pool.buffer.Invalidate();
    const auto out = pool.buffer.Mapped();
    CHECK(std::array{out[0], out[page], out[2 * page], out[3 * page]} ==
          std::array<u8, 4>{10, 12, 11, 13});
}

TEST_CASE("NVN cubemap views cover six faces whatever layer count they name", "[nvn][draw]") {
    using Vulkan::Nvn::TexTarget;
    using Vulkan::Nvn::ViewLayerCount;
    CHECK(ViewLayerCount(TexTarget::Cubemap, true, 1, 0, 6) == 6);
    CHECK(ViewLayerCount(TexTarget::Cubemap, false, 0, 0, 6) == 6);
    CHECK(ViewLayerCount(TexTarget::Cubemap, true, 1, 6, 12) == 6);
    CHECK(ViewLayerCount(TexTarget::Cubemap, true, 1, 2, 6) == 4);
    CHECK(ViewLayerCount(TexTarget::Dim2DArray, true, 1, 0, 6) == 1);
    CHECK(ViewLayerCount(TexTarget::Dim2DArray, true, 4, 3, 6) == 3);
    CHECK(ViewLayerCount(TexTarget::Dim2DArray, false, 0, 2, 6) == 4);
}

TEST_CASE("NVN render target views with no layer count cover the remaining layers", "[nvn][draw]") {
    using Vulkan::Nvn::RenderTargetLayerCount;
    CHECK(RenderTargetLayerCount(true, 0, 0, 64) == 64);
    CHECK(RenderTargetLayerCount(true, 0, 10, 64) == 54);
    CHECK(RenderTargetLayerCount(false, 0, 0, 6) == 6);
    CHECK(RenderTargetLayerCount(true, 1, 3, 6) == 1);
    CHECK(RenderTargetLayerCount(true, 4, 3, 6) == 3);
    CHECK(RenderTargetLayerCount(true, 0, 0, 1) == 1);
}

TEST_CASE("NVN draw: a mipmapped 2D texture can be bound through a typed placeholder",
          "[nvn][draw]") {
    using T = VtxShader::TextureType;
    auto source = std::make_shared<Vulkan::Nvn::Storage>();
    source->type = VK_IMAGE_TYPE_2D;
    source->extent = {256, 256, 1};
    source->levels = 9;
    source->layers = 1;
    source->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    source->samples = VK_SAMPLE_COUNT_1_BIT;

    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorArrayCube, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color3D, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color1D, false, true));
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color2D, false, true));
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, true, true));

    source->extent.height = 128;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color3D, false, true));
    CHECK(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color1D, false, true));
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::Color1D, false, false));

    source->extent.height = 256;
    source->samples = VK_SAMPLE_COUNT_2_BIT;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    source->samples = VK_SAMPLE_COUNT_1_BIT;
    source->layers = 6;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
    source->layers = 1;
    source->host.depth = true;
    CHECK_FALSE(Vulkan::Nvn::CanBindAsTypedPlaceholder(*source, T::ColorCube, false, true));
}

TEST_CASE("NVN draw: raw memory mirror uploads leave a live render pass", "[nvn][draw][mirror]") {
    using namespace AmpereExec;
    const auto switch2 = Settings::CurrentProgramIsSwitch2();
    const auto fallback = Settings::GetNvnFallbackReason();
    const auto path = Settings::values.graphics_path.GetValue();
    SCOPE_EXIT {
        Settings::SetCurrentProgramIsSwitch2(switch2);
        Settings::SetNvnFallbackReason(fallback);
        Settings::values.graphics_path.SetValue(path);
    };
    Settings::SetCurrentProgramIsSwitch2(true);
    Settings::SetNvnFallbackReason({});
    Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);
    auto vulkan = std::make_unique<HeadlessVulkan>();
    const auto& device = *vulkan->device;
    if (!device.IsExtExternalMemoryHostSupported() || !device.IsBufferDeviceAddressSupported() ||
        !device.IsShaderInt64Supported() || !device.IsDescriptorAliasingSupported()) {
        SKIP("Requires host imports and raw global memory");
    }
    ::Rig rig{*vulkan, {.background_backing = false, .barrier_merge = 1}};
    rig.memory.track_writes = true;
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    constexpr u32 value = 0x12345678;
    constexpr u32 storage = VC::StorageBufferBase(VC::ShaderStage::Vertex);
    const std::array program{
        Inst{{0x00047802, BUFFER_POOL_VA, 0x00000f00, Sched}},
        Inst{{0x00057802, 0, 0x00000f00, Sched}}, Ldg(6, 4, 0),
        MovC0(2, storage), MovC0(3, storage + 4), Stg(2, 0, 6), Exit};
    VC::ProgramDesc vertex{.serial = 11, .stage_mask = 1};
    vertex.control[0].resize(0x100);
    vertex.code[0].resize(0x100);
    const auto put = [&](u32 offset, u32 word) {
        std::memcpy(vertex.control[0].data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, VC::GraphicsHeaderBytes + sizeof(program));
    put(0x40, 0x100);
    put(0x44, 0x100);
    vertex.control[0][0x4c] = 12;
    vertex.code[0][1] = 4;
    std::memcpy(vertex.code[0].data() + VC::GraphicsHeaderBytes, program.data(), sizeof(program));
    rig.context.CreateProgram(vertex);

    std::vector<u64> list;
    Push(list, VC::Op::ClearBuffer, VC::ClearBufferPayload{BUFFER_POOL_VA, 4, value});
    SetTargets(list, {Target(10)});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 16, 16}));
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    Push(list, VC::Op::BindProgram, VC::BindProgramPayload{vertex.serial, vertex.stage_mask});
    Push(list, VC::Op::BindStorageBuffers, VC::BindBuffersPayload{.stage = 0, .count = 1},
         Bytes(VC::BufferRange{BUFFER_POOL_VA + 4096, 16}));
    for (u32 i = 0; i < 2; ++i) {
        Push(list, VC::Op::Draw, VC::DrawPayload{.mode = 0, .count = 1, .instance_count = 1});
    }
    rig.Run(std::move(list), {2, 10, 11});
    const auto stats = rig.context.Stats();
    std::vector<VC::SinkStat> rows;
    rig.context.CollectStats(rows);
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
    CHECK(stats.pools_imported == 1);
    CHECK(stats.raw_global_draws == 2);
    CHECK(stats.vram_mirrors == 1);
    CHECK(stats.vram_copy_in_bytes == 1_MiB);
    u32 stored{};
    std::memcpy(&stored, rig.readback + 4096, sizeof(stored));
    CHECK(stored == value);
    const auto passes = std::ranges::find(rows, "render_pass_begins", &VC::SinkStat::reason);
    REQUIRE(passes != rows.end());
    CHECK(passes->count == 2);
}

TEST_CASE("NVN draw: a render target pass clears with a scissor", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {0.2f, 0.4f, 0.6f, 0.8f});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{16, 8, 16, 32}));
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    rig.Run(std::move(list), {10});

    const auto inside = Texel(rig.readback, 0, 20, 20);
    CHECK(Near(inside[0], 255));
    CHECK(Near(inside[1], 0));
    CHECK(Near(inside[2], 0));
    CHECK(Near(inside[3], 255));
    for (const auto& [x, y] : {std::pair{15u, 20u}, std::pair{32u, 20u}, std::pair{20u, 7u},
                               std::pair{20u, 40u}, std::pair{0u, 0u}, std::pair{63u, 63u}}) {
        const auto outside = Texel(rig.readback, 0, x, y);
        INFO("texel " << x << "," << y);
        CHECK(Near(outside[0], 51));
        CHECK(Near(outside[1], 102));
        CHECK(Near(outside[2], 153));
        CHECK(Near(outside[3], 204));
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN upscale: NDSR reconstructs a sharp edge before the HUD", "[nvn][upscale]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    constexpr s32 r11g11b10_float = 0x3F;
    rig.context.CreateTexture(MakeTexture(10, r11g11b10_float, 0));
    rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
    rig.context.CreateTexture(MakeTexture(13, r11g11b10_float, 128 * 1024));
    VC::ProgramDesc network{};
    network.serial = 12;
    network.stage_mask = 1u << 5;
    auto& control = network.control[5];
    control.resize(0x100);
    const auto put = [&](size_t offset, u32 word) {
        std::memcpy(control.data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, 16);
    put(0x40, 16);
    put(0x44, 16);
    control[0x56] = 5;
    put(0x58, 128);
    put(0x5c, 1);
    put(0x60, 1);
    control[0xa9] = 8;
    control[0xb3] = 1;
    control[0xb6] = 2;
    control[0xba] = 0x48;
    network.code[5].resize(16);
    const u32 hmma = VideoCore::Upscaler::Sm86HmmaOpcode;
    std::memcpy(network.code[5].data(), &hmma, sizeof(hmma));
    rig.context.CreateProgram(network);

    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {0, 0, 0, 1});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{32, 0, 32, 64}));
    ClearColor(list, {1, 1, 1, 1});
    Push(list, VC::Op::BindProgram, VC::BindProgramPayload{network.serial, network.stage_mask});
    const auto dispatch = [&](u64 input, u64 output, const std::array<u32, 8>& rects) {
        Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{5, 0, 1}, Bytes(input));
        Push(list, VC::Op::BindImages, VC::BindHandlesPayload{5, 0, 1}, Bytes(output));
        Push(list, VC::Op::PushConstants, VC::PushConstantsPayload{1, 0, sizeof(rects)}, Bytes(rects));
        Push(list, VC::Op::Dispatch, VC::DispatchPayload{1, 1, 1});
    };
    dispatch(1, 3, {16, 16, 31, 31, 0, 0, 63, 63});
    dispatch(3, 2, {0, 0, 63, 63, 0, 0, 63, 63});
    CopyToBuffer(list, 11, BUFFER_POOL_VA);
    dispatch(2, 3, {0, 0, 31, 31, 0, 0, 63, 63});
    dispatch(3, 2, {0, 0, 63, 63, 0, 0, 63, 63});
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
    dispatch(1, 2, {16, 16, 31, 31, 8, 8, 47, 47});
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 128 * 1024);

    VC::EvaluateDlssPayload previous{};
    previous.input = Target(10);
    previous.output = Target(11);
    previous.input_base = {16, 16};
    previous.input_width = previous.input_height = 32;
    previous.output_width = previous.output_height = 32;
    Push(list, VC::Op::EvaluateDlss, previous);
    dispatch(2, 3, {0, 0, 31, 31, 0, 0, 63, 63});
    dispatch(3, 2, {0, 0, 63, 63, 0, 0, 63, 63});
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 192 * 1024);
    PushEnd(list);
    auto submission = MakeSubmission(1, std::move(list), {10, 11, 12, 13});
    submission.texture_pool_snapshot =
        VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, 10, 11, 13})};
    rig.context.Submit(std::move(submission));
    REQUIRE(rig.context.Wait(1, 20s));
    REQUIRE(rig.context.Stats().ops_failed == 0);
    REQUIRE(rig.context.Stats().ops_unsupported == 0);
    const auto red = [&](u32 snapshot, u32 x) {
        return static_cast<int>(Texel(rig.readback, snapshot * 64 * 1024, x, 32)[0]);
    };
    CHECK(red(0, 8) == 0);
    CHECK(red(0, 56) >= 253);
    CHECK(red(0, 31) < 63);
    CHECK(red(0, 32) > 192);
    CHECK(red(1, 56) == 0);
    CHECK(red(2, 48) >= 253);
    CHECK(red(2, 56) == 0);
    constexpr int r11_step_in_unorm8 = 2;
    CHECK(std::abs(red(3, 31) - 64) <= r11_step_in_unorm8);
    CHECK(std::abs(red(3, 32) - 191) <= r11_step_in_unorm8);
}

TEST_CASE("NVN draw: a color clear honours the channel write mask", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {0.2f, 0.4f, 0.6f, 0.8f});
    ClearColor(list, {1.0f, 1.0f, 1.0f, 1.0f}, 0x9);
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    rig.Run(std::move(list), {10});

    for (const auto& [x, y] : {std::pair{0u, 0u}, std::pair{31u, 17u}, std::pair{63u, 63u}}) {
        const auto texel = Texel(rig.readback, 0, x, y);
        INFO("texel " << x << "," << y);
        CHECK(Near(texel[0], 255));
        CHECK(Near(texel[1], 102));
        CHECK(Near(texel[2], 153));
        CHECK(Near(texel[3], 255));
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: ClearTexture masks an unbound texture without changing draw state", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
    std::vector<u64> list;
    SetTargets(list, {Target(11)});
    ClearColor(list, {0, 0, 0, 1});
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 8, 8}));

    VC::ClearTexturePayload clear{.texture = {.serial = 10}};
    const std::array initial{0.2f, 0.4f, 0.6f, 0.8f};
    std::memcpy(clear.color, initial.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
    const std::array white{1.0f, 1.0f, 1.0f, 1.0f};
    std::memcpy(clear.color, white.data(), sizeof(clear.color));
    clear.region = {0, 0, 0, 8, 8, 1};
    Push(list, VC::Op::ClearTexture, clear, {}, 0);
    clear.region = {16, 8, 0, 16, 32, 1};
    Push(list, VC::Op::ClearTexture, clear, {}, 0x9);
    ClearColor(list, {0, 1, 0, 1});
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
    rig.Run(std::move(list), {10, 11});

    CHECK(Texel(rig.readback, 0, 16, 8) == std::array<u8, 4>{255, 102, 153, 255});
    CHECK(Texel(rig.readback, 0, 31, 39) == std::array<u8, 4>{255, 102, 153, 255});
    for (const auto& [x, y] : {std::pair{15u, 20u}, std::pair{32u, 20u}, std::pair{20u, 7u},
                               std::pair{20u, 40u}, std::pair{0u, 0u}, std::pair{63u, 63u}}) {
        CAPTURE(x, y);
        CHECK(Texel(rig.readback, 0, x, y) == std::array<u8, 4>{51, 102, 153, 204});
    }
    CHECK(Texel(rig.readback, 64 * 1024, 4, 4) == std::array<u8, 4>{0, 255, 0, 255});
    CHECK(Texel(rig.readback, 64 * 1024, 20, 20) == std::array<u8, 4>{0, 0, 0, 255});
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: integer ClearTexture masks a whole level", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    for (const bool is_signed : {false, true}) {
        CAPTURE(is_signed);
        Rig rig{*vulkan};
        rig.context.CreateTexture(MakeTexture(10, is_signed ? 0x28 : 0x27, 0));
        std::vector<u64> list;
        VC::ClearTexturePayload clear{
            .texture = {.serial = 10}, .is_integer = 1, .color = {11, 22, 33, 44}};
        Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
        std::fill_n(clear.color, 4, is_signed ? static_cast<u32>(-7) : 249u);
        Push(list, VC::Op::ClearTexture, clear, {}, 0x6);
        CopyToBuffer(list, 10, BUFFER_POOL_VA);
        rig.Run(std::move(list), {10});
        CHECK(Texel(rig.readback, 0, 0, 0) == std::array<u8, 4>{11, 249, 249, 44});
        CHECK(Texel(rig.readback, 0, 63, 63) == std::array<u8, 4>{11, 249, 249, 44});
        CHECK(rig.context.Stats().ops_failed == 0);
        CHECK(rig.context.Stats().ops_unsupported == 0);
    }
}

TEST_CASE("NVN draw: switching render targets keeps both images' contents", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
    rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
    std::vector<u64> list;
    SetTargets(list, {Target(10)});
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    SetTargets(list, {Target(11)});
    ClearColor(list, {0.0f, 0.0f, 1.0f, 1.0f});
    CopyToBuffer(list, 10, BUFFER_POOL_VA);
    CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
    rig.Run(std::move(list), {10, 11});
    const auto a = Texel(rig.readback, 0, 5, 5);
    const auto b = Texel(rig.readback, 64 * 1024, 5, 5);
    CHECK((Near(a[0], 255) && Near(a[2], 0)));
    CHECK((Near(b[0], 0) && Near(b[2], 255)));
    CHECK(rig.context.Stats().ops_failed == 0);
}

TEST_CASE("NVN draw: merged barriers leave the same pictures and buffers", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    constexpr const char* REQUESTS = "memory barriers recorded (ALL_COMMANDS, between replayed ops)";
    constexpr const char* FOLDED =
        "barrier merge: barrier requests folded into one still waiting for its next command (no "
        "command between them)";
    constexpr const char* EMITTED =
        "barrier merge: barrier commands recorded for waiting requests (each stands for one or "
        "more requests)";
    const std::array<u8, 16> update{9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
    constexpr u64 UPDATE_AT = BUFFER_POOL_VA + 192 * 1024;
    constexpr u64 COPY_TO = BUFFER_POOL_VA + 192 * 1024 + 4096;
    std::vector<u8> first_result;
    u64 off_requests = 0;
    for (const u32 merge : {0u, 1u, 4u}) {
        INFO("merge mode " << merge);
        Rig rig{*vulkan, Vulkan::Nvn::ContextOptions{.barrier_merge = merge}};
        rig.context.CreateTexture(MakeTexture(10, 0x25, 0));
        rig.context.CreateTexture(MakeTexture(11, 0x25, 64 * 1024));
        std::vector<u64> list;
        SetTargets(list, {Target(10)});
        ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
        ClearColor(list, {0.0f, 1.0f, 0.0f, 1.0f}, 0x2);
        Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{UPDATE_AT, 16},
             update);
        Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{0, 16}, update);
        SetTargets(list, {Target(11)});
        ClearColor(list, {0.0f, 0.0f, 1.0f, 1.0f});
        ClearColor(list, {1.0f, 0.0f, 1.0f, 1.0f}, 0x5);
        Push(list, VC::Op::CopyBufferToBuffer,
             VC::CopyBufferToBufferPayload{.src = UPDATE_AT, .dst = COPY_TO, .size = 16});
        CopyToBuffer(list, 10, BUFFER_POOL_VA);
        CopyToBuffer(list, 11, BUFFER_POOL_VA + 64 * 1024);
        rig.Run(std::move(list), {10, 11});
        REQUIRE(rig.context.Stats().ops_failed == 0);

        const auto a = Texel(rig.readback, 0, 5, 5);
        const auto b = Texel(rig.readback, 64 * 1024, 5, 5);
        CHECK((Near(a[0], 255) && Near(a[1], 255) && Near(a[2], 0)));
        CHECK((Near(b[0], 255) && Near(b[1], 0) && Near(b[2], 255)));
        CHECK(std::memcmp(rig.readback + 192 * 1024 + 4096, update.data(), update.size()) == 0);

        const auto stat = [&](std::string_view reason) {
            std::vector<VC::SinkStat> rows;
            rig.context.CollectStats(rows);
            const auto it = std::ranges::find(rows, reason, &VC::SinkStat::reason);
            return it == rows.end() ? ~u64{0} : it->count;
        };
        const u64 requests = stat(REQUESTS);
        if (merge == 0) {
            first_result.assign(rig.readback, rig.readback + 1_MiB);
            off_requests = requests;
            CHECK(stat(FOLDED) == 0);
            CHECK(stat(EMITTED) == 0);
        } else {
            CHECK(std::memcmp(first_result.data(), rig.readback, first_result.size()) == 0);
            CHECK(requests <= off_requests);
            CHECK(stat(FOLDED) != ~u64{0});
            CHECK(stat(EMITTED) <= requests);
        }
    }
}

TEST_CASE("NVN draw: depth and partial stencil clears", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(20, 0x34, 0));
    rig.context.CreateTexture(MakeTexture(21, 0x31, 128 * 1024));
    std::vector<u64> list;
    SetTargets(list, {}, Target(20));
    Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{0.5f, 1, 0, 0});
    CopyToBuffer(list, 20, BUFFER_POOL_VA);
    SetTargets(list, {}, Target(21));
    Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{0.0f, 0, 0xAA, 0xFF});
    Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{0.0f, 0, 0x55, 0x0F});
    VC::CopyBufferTexturePayload copy{};
    copy.buffer = BUFFER_POOL_VA + 64 * 1024;
    copy.texture = {.serial = 21, .level = 0, .layer = 0};
    copy.region = {0, 0, 0, TEX_SIZE, TEX_SIZE, 1};
    Push(list, VC::Op::CopyTextureToBuffer, copy);
    rig.Run(std::move(list), {20, 21});

    float depth;
    std::memcpy(&depth, rig.readback + 100, sizeof(depth));
    CHECK(depth == 0.5f);
    const u8 stencil = rig.readback[64 * 1024 + 700];
    INFO("stencil " << int(stencil));
    CHECK(stencil == 0xA5);
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: inline uniform updates reach memory before later copies", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    std::vector<u8> data(256);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<u8>(i * 5 + 1);
    }
    std::vector<u64> list;
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{BUFFER_POOL_VA + 4096, 256},
         data);
    Push(list, VC::Op::CopyBufferToBuffer,
         VC::CopyBufferToBufferPayload{.src = BUFFER_POOL_VA + 4096, .dst = BUFFER_POOL_VA + 8192,
                                       .size = 256});
    rig.Run(std::move(list), {});
    CHECK(std::memcmp(rig.readback + 8192, data.data(), data.size()) == 0);
    CHECK(rig.context.Stats().ops_failed == 0);
}

TEST_CASE("NVN draw: inline uniform updates of the same bytes keep the last one", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    const auto filled = [](size_t size, u8 seed) {
        std::vector<u8> bytes(size);
        for (size_t i = 0; i < bytes.size(); ++i) {
            bytes[i] = static_cast<u8>(i * 3 + seed);
        }
        return bytes;
    };
    const std::vector<u8> first = filled(64, 1);
    const std::vector<u8> second = filled(64, 100);
    const std::vector<u8> part = filled(16, 200);
    constexpr u64 AT = BUFFER_POOL_VA + 4096;
    std::vector<u64> list;
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{AT, 64}, first);
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{AT, 64}, second);
    Push(list, VC::Op::UpdateUniformBuffer, VC::UpdateUniformBufferPayload{AT + 8, 16}, part);
    Push(list, VC::Op::CopyBufferToBuffer,
         VC::CopyBufferToBufferPayload{.src = AT, .dst = BUFFER_POOL_VA + 8192, .size = 64});
    rig.Run(std::move(list), {});

    std::vector<u8> expected = second;
    std::memcpy(expected.data() + 8, part.data(), part.size());
    CHECK(std::memcmp(rig.readback + 8192, expected.data(), expected.size()) == 0);
    CHECK(rig.context.Stats().ops_failed == 0);
    const auto stat = [&](std::string_view reason) {
        std::vector<VC::SinkStat> rows;
        rig.context.CollectStats(rows);
        const auto it = std::ranges::find(rows, reason, &VC::SinkStat::reason);
        return it == rows.end() ? ~u64{0} : it->count;
    };
    CHECK(stat("inline_uniform_updates: rewritten whole by a later one (no copy)") == 1);
    CHECK(stat("inline_uniform_updates: transfer barriers between overlapping copies") == 1);
}

namespace {

constexpr u32 SLICES = 4;

VC::TextureDesc Make3DTexture(u64 serial, u64 pool_offset) {
    VC::TextureDesc desc = MakeTexture(serial, 0x25, pool_offset);
    desc.target = 2;
    desc.depth = SLICES;
    return desc;
}

VC::RenderTargetRef SliceTarget(u64 serial, u32 slice, u32 count = 1) {
    VC::RenderTargetRef ref{};
    ref.texture = {.serial = serial, .level = 0, .layer = slice};
    ref.view.set_layers = 1;
    ref.view.min_layer = static_cast<u16>(slice);
    ref.view.nlayers = static_cast<u16>(count);
    return ref;
}

void CopySliceToBuffer(std::vector<u64>& list, u64 texture, u32 slice, u64 buffer) {
    VC::CopyBufferTexturePayload copy{};
    copy.buffer = buffer;
    copy.texture = {.serial = texture, .level = 0, .layer = 0};
    copy.region = {0, 0, static_cast<s32>(slice), TEX_SIZE, TEX_SIZE, 1};
    Push(list, VC::Op::CopyTextureToBuffer, copy);
}

}

TEST_CASE("NVN draw: a masked ClearTexture covers every slice of a full 3D level", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(30, 0));
    std::vector<u64> list;
    VC::ClearTexturePayload clear{.texture = {.serial = 30}};
    Push(list, VC::Op::ClearTexture, clear, {}, 0xF);
    const std::array white{1.0f, 1.0f, 1.0f, 1.0f};
    std::memcpy(clear.color, white.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearTexture, clear, {}, 0x5);
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CopySliceToBuffer(list, 30, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {30});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CAPTURE(slice);
        CHECK(Texel(rig.readback, slice * 64 * 1024, 30, 30) == std::array<u8, 4>{255, 0, 255, 0});
    }
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: slices of a 3D texture are render targets", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(30, 0));
    std::vector<u64> list;
    SetTargets(list, {SliceTarget(30, 1)});
    ClearColor(list, {1.0f, 0.0f, 0.0f, 1.0f});
    SetTargets(list, {SliceTarget(30, 2)});
    ClearColor(list, {0.0f, 1.0f, 0.0f, 1.0f});
    SetTargets(list, {SliceTarget(30, 3, 1)});
    ClearColor(list, {0.0f, 0.0f, 1.0f, 1.0f});
    for (u32 slice = 1; slice <= 3; ++slice) {
        CopySliceToBuffer(list, 30, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {30});

    const auto s1 = Texel(rig.readback, 64 * 1024, 10, 10);
    const auto s2 = Texel(rig.readback, 2 * 64 * 1024, 10, 10);
    const auto s3 = Texel(rig.readback, 3 * 64 * 1024, 63, 63);
    CHECK((Near(s1[0], 255) && Near(s1[1], 0) && Near(s1[2], 0)));
    CHECK((Near(s2[0], 0) && Near(s2[1], 255) && Near(s2[2], 0)));
    CHECK((Near(s3[0], 0) && Near(s3[1], 0) && Near(s3[2], 255)));
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: a slice range of a 3D texture clears every slice of the range", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(31, 0));
    std::vector<u64> list;
    SetTargets(list, {SliceTarget(31, 0, SLICES)});
    ClearColor(list, {0.0f, 0.0f, 0.0f, 1.0f});
    SetTargets(list, {SliceTarget(31, 1, 2)});
    ClearColor(list, {1.0f, 1.0f, 0.0f, 1.0f});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CopySliceToBuffer(list, 31, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {31});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        const auto texel = Texel(rig.readback, slice * 64 * 1024, 7, 7);
        INFO("slice " << slice);
        const bool in_range = slice == 1 || slice == 2;
        CHECK(Near(texel[0], in_range ? 255 : 0));
        CHECK(Near(texel[1], in_range ? 255 : 0));
        CHECK(Near(texel[2], 0));
    }
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: a masked clear on a 3D texture slice only touches that slice", "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    Rig rig{*vulkan};
    rig.context.CreateTexture(Make3DTexture(32, 0));
    std::vector<u64> list;
    SetTargets(list, {SliceTarget(32, 0, SLICES)});
    ClearColor(list, {0.2f, 0.4f, 0.6f, 0.8f});
    SetTargets(list, {SliceTarget(32, 2)});
    ClearColor(list, {1.0f, 1.0f, 1.0f, 1.0f}, 0x9);
    for (u32 slice = 0; slice < SLICES; ++slice) {
        CopySliceToBuffer(list, 32, slice, BUFFER_POOL_VA + slice * 64 * 1024);
    }
    rig.Run(std::move(list), {32});
    for (u32 slice = 0; slice < SLICES; ++slice) {
        const auto texel = Texel(rig.readback, slice * 64 * 1024, 30, 30);
        INFO("slice " << slice);
        CHECK(Near(texel[0], slice == 2 ? 255 : 51));
        CHECK(Near(texel[1], 102));
        CHECK(Near(texel[2], 153));
        CHECK(Near(texel[3], slice == 2 ? 255 : 204));
    }
    CHECK(rig.context.Stats().ops_failed == 0);
    CHECK(rig.context.Stats().ops_unsupported == 0);
}

TEST_CASE("NVN draw: viewport and winding rules of the window origin", "[nvn]") {
    using Vulkan::Nvn::PresentFlipsY;
    using Vulkan::Nvn::ToVulkanViewport;
    using Vulkan::Nvn::ViewportRect;
    using Vulkan::Nvn::VulkanFrontFaceCcw;

    const ViewportRect full{0.0f, 0.0f, 1440.0f, 810.0f};
    for (const bool lower_left : {false, true}) {
        const ViewportRect v = ToVulkanViewport(full, lower_left);
        CHECK(v.x == 0.0f);
        CHECK(v.y == (lower_left ? 0.0f : 810.0f));
        CHECK(v.width == 1440.0f);
        CHECK(v.height == (lower_left ? 810.0f : -810.0f));
    }

    const ViewportRect sub{10.0f, 100.0f, 200.0f, 300.0f};
    const ViewportRect upper = ToVulkanViewport(sub, false);
    CHECK(upper.y == 400.0f);
    CHECK(upper.height == -300.0f);
    const ViewportRect lower = ToVulkanViewport(sub, true);
    CHECK(lower.y == 100.0f);
    CHECK(lower.height == 300.0f);

    const ViewportRect inverted = ToVulkanViewport(sub, false, true);
    CHECK(inverted.y == 100.0f);
    CHECK(inverted.height == 300.0f);

    CHECK(PresentFlipsY(0));
    CHECK_FALSE(PresentFlipsY(1));

    CHECK(VulkanFrontFaceCcw(true, false));
    CHECK_FALSE(VulkanFrontFaceCcw(false, false));
    CHECK_FALSE(VulkanFrontFaceCcw(true, true));
    CHECK(VulkanFrontFaceCcw(false, true));
    for (const bool lower_left : {false, true}) {
        const bool positive_height = ToVulkanViewport(full, lower_left).height > 0.0f;
        CHECK(positive_height == lower_left);
        const float sign = positive_height ? 1.0f : -1.0f;
        const float fb[3][2]{{0.0f, -sign}, {1.0f, -sign}, {0.0f, sign}};
        float area = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const int j = (i + 1) % 3;
            area += fb[i][0] * fb[j][1] - fb[j][0] * fb[i][1];
        }
        area *= -0.5f;
        CHECK((area > 0.0f) == VulkanFrontFaceCcw(true, positive_height));
    }
    CHECK_FALSE(VulkanFrontFaceCcw(true, false, true));
}

TEST_CASE("NVN draw: block views of compressed textures alias one level in blocks", "[nvn]") {
    using namespace Vulkan::Nvn;
    constexpr s32 BC4 = 0x49;
    constexpr s32 BC7 = 0x4D;
    constexpr s32 RGBA8 = 0x25;
    constexpr s32 RGBA16_UINT = 0x2C;
    constexpr s32 RGBA32_UINT = 0x2F;
    CHECK(IsBlockView(BC4, RGBA16_UINT));
    CHECK(IsBlockView(BC7, RGBA32_UINT));
    CHECK_FALSE(IsBlockView(BC4, RGBA8));
    CHECK_FALSE(IsBlockView(RGBA8, RGBA16_UINT));
    CHECK_FALSE(IsBlockView(BC4, BC4));

    const TextureLayoutDesc base{.target = static_cast<s32>(TexTarget::Dim2DArray),
                                 .format = BC4,
                                 .width = 1040,
                                 .height = 1040,
                                 .depth = 3,
                                 .levels = 9};
    const TextureLayout base_layout = ComputeTextureLayout(base);
    for (u32 layer = 0; layer < 3; ++layer) {
        for (u32 level = 0; level < 9; ++level) {
            INFO("layer " << layer << " level " << level);
            const auto alias = BlockViewAliasOf(base, RGBA16_UINT, level, layer);
            REQUIRE(alias.has_value());
            const u32 texels = (std::max)(1040u >> level, 1u);
            CHECK(alias->desc.width == (texels + 3) / 4);
            CHECK(alias->desc.height == (texels + 3) / 4);
            CHECK(alias->desc.levels == 1);
            CHECK(alias->desc.format == RGBA16_UINT);
            CHECK(alias->offset == layer * base_layout.layer_size + TextureLevelOffset(base, level));
            u32 base_h = 0, base_d = 0, alias_h = 0, alias_d = 0;
            TextureLevelTiles(base, level, base_h, base_d);
            TextureLevelTiles(alias->desc, 0, alias_h, alias_d);
            CHECK(alias_h == base_h);
            CHECK(TextureLevelGobs(alias->desc, 0) == TextureLevelGobs(base, level));
            const u64 next = level + 1 < 9 ? TextureLevelOffset(base, level + 1)
                                           : base_layout.layer_size;
            CHECK(ComputeTextureLayout(alias->desc).size <= next - TextureLevelOffset(base, level));
        }
    }
    CHECK_FALSE(BlockViewAliasOf(base, RGBA8, 0, 0).has_value());
    CHECK_FALSE(BlockViewAliasOf(base, RGBA16_UINT, 9, 0).has_value());
    CHECK_FALSE(BlockViewAliasOf(base, RGBA16_UINT, 0, 3).has_value());

    for (const u32 levels : {1u, 4u}) {
        const TextureLayoutDesc volume{.target = static_cast<s32>(TexTarget::Dim3D),
                                       .format = BC4,
                                       .width = 64,
                                       .height = 64,
                                       .depth = 64,
                                       .levels = levels};
        const TextureLayout volume_layout = ComputeTextureLayout(volume);
        REQUIRE(volume_layout.tile_d > 0);
        for (u32 level = 0; level < levels; ++level) {
            INFO("levels " << levels << " level " << level);
            const auto alias = BlockViewAliasOf(volume, RGBA16_UINT, level, 0);
            REQUIRE(alias.has_value());
            CHECK(alias->desc.target == static_cast<s32>(TexTarget::Dim3D));
            CHECK(alias->desc.width == (64u >> level) / 4);
            CHECK(alias->desc.height == (64u >> level) / 4);
            CHECK(alias->desc.depth == 64u >> level);
            CHECK(alias->desc.levels == 1);
            CHECK(alias->offset == TextureLevelOffset(volume, level));
            u32 base_h = 0, base_d = 0, alias_h = 0, alias_d = 0;
            TextureLevelTiles(volume, level, base_h, base_d);
            TextureLevelTiles(alias->desc, 0, alias_h, alias_d);
            CHECK(alias_h == base_h);
            CHECK(alias_d == base_d);
            CHECK(TextureLevelGobs(alias->desc, 0) == TextureLevelGobs(volume, level));
            const u64 next = level + 1 < levels ? TextureLevelOffset(volume, level + 1)
                                                : volume_layout.layer_size;
            CHECK(ComputeTextureLayout(alias->desc).size == next - TextureLevelOffset(volume, level));
        }
        CHECK_FALSE(BlockViewAliasOf(volume, RGBA16_UINT, 0, 1).has_value());
    }
    TextureLayoutDesc line = base;
    line.target = static_cast<s32>(TexTarget::Dim1D);
    CHECK_FALSE(BlockViewAliasOf(line, RGBA16_UINT, 0, 0).has_value());
}

namespace {

void ClearColorUint(std::vector<u64>& list, std::array<u32, 4> color) {
    VC::ClearColorPayload clear{};
    clear.index = 0;
    clear.mask = 0xF;
    clear.is_integer = 1;
    std::memcpy(clear.color, color.data(), sizeof(clear.color));
    Push(list, VC::Op::ClearColor, clear);
}

VC::RenderTargetRef BlockTarget(u64 serial, u32 level, s32 view_format) {
    VC::RenderTargetRef ref = Target(serial);
    ref.texture.level = level;
    ref.view.set_format = 1;
    ref.view.format = static_cast<u16>(view_format);
    return ref;
}

std::array<u16, 4> Block(const u8* readback, u64 base, u32 index) {
    std::array<u16, 4> words{};
    std::memcpy(words.data(), readback + base + u64{index} * 8, sizeof(words));
    return words;
}

}

TEST_CASE("NVN draw: rendering through a block view writes the compressed texture's blocks",
          "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    if (!vulkan->device->IsOptimalBcnSupported()) {
        SKIP("the device has no native BC4 images to read the blocks of");
    }
    constexpr s32 BC4 = 0x49;
    constexpr s32 RGBA16_UINT = 0x2C;
    Rig rig{*vulkan};
    VC::TextureDesc bc4 = MakeTexture(20, BC4, 0);
    bc4.levels = 2;
    rig.context.CreateTexture(bc4);

    constexpr std::array<u32, 4> A{0x1111, 0x2222, 0x3333, 0x4444};
    constexpr std::array<u32, 4> B{0xA1B2, 0xC3D4, 0xE5F6, 0x0718};
    constexpr std::array<u32, 4> C{0x0F0E, 0x0D0C, 0x0B0A, 0x0908};
    std::vector<u64> list;
    SetTargets(list, {BlockTarget(20, 0, RGBA16_UINT)});
    ClearColorUint(list, A);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{4, 2, 4, 4}));
    ClearColorUint(list, B);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 8, 8}));
    SetTargets(list, {BlockTarget(20, 1, RGBA16_UINT)});
    ClearColorUint(list, C);
    for (const u32 level : {0u, 1u}) {
        VC::CopyBufferTexturePayload copy{};
        copy.buffer = BUFFER_POOL_VA + level * 64 * 1024;
        copy.texture = {.serial = 20, .level = level, .layer = 0};
        const s32 size = static_cast<s32>(TEX_SIZE >> level);
        copy.region = {0, 0, 0, size, size, 1};
        Push(list, VC::Op::CopyTextureToBuffer, copy);
    }
    rig.Run(std::move(list), {20});

    const auto words = [](const std::array<u32, 4>& c) {
        return std::array<u16, 4>{static_cast<u16>(c[0]), static_cast<u16>(c[1]),
                                  static_cast<u16>(c[2]), static_cast<u16>(c[3])};
    };
    for (u32 y = 0; y < 16; ++y) {
        for (u32 x = 0; x < 16; ++x) {
            INFO("level 0 block " << x << "," << y);
            const bool inside = x >= 4 && x < 8 && y >= 2 && y < 6;
            CHECK(Block(rig.readback, 0, y * 16 + x) == words(inside ? B : A));
        }
    }
    for (u32 index = 0; index < 64; ++index) {
        INFO("level 1 block " << index);
        CHECK(Block(rig.readback, 64 * 1024, index) == words(C));
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: a dispatch keeps its buffers after the renderer copies a block view",
          "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    if (!vulkan->device->IsOptimalBcnSupported()) {
        SKIP("the device has no native BC4 images to read the blocks of");
    }
    constexpr s32 BC4 = 0x49;
    constexpr s32 RGBA16_UINT = 0x2C;
    constexpr u32 THREADS = 32;
    constexpr u64 COUNTERS_OFFSET = 512 * 1024;
    Rig rig{*vulkan};
    rig.context.CreateTexture(MakeTexture(20, BC4, 0));

    // Each thread adds one to its own word of the storage buffer.
    const std::array<AmpereExec::Inst, 9> shader{{
        AmpereExec::S2R(4, 33),
        AmpereExec::MovC0(2, 0x20),
        AmpereExec::MovC0(3, 0x24),
        AmpereExec::MulImm(4, 4, 4),
        AmpereExec::Add(2, 2, 4),
        AmpereExec::Ldg(5, 2, 0),
        {{0x05057810, 1, 0x07ffe0ff, AmpereExec::Sched}},
        AmpereExec::Stg(2, 0, 5),
        AmpereExec::Exit,
    }};
    VC::ProgramDesc program{};
    program.serial = 22;
    program.stage_mask = 1u << 5;
    std::vector<u8>& control = program.control[5];
    control.resize(0x100);
    const auto put = [&](size_t offset, u32 word) {
        std::memcpy(control.data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, sizeof(shader));
    put(0x40, sizeof(shader));
    put(0x44, sizeof(shader));
    control[0x4c] = 32;
    control[0x56] = 5;
    put(0x58, THREADS);
    put(0x5c, 1);
    put(0x60, 1);
    control[0xb1] = 1;
    control[0xb2] = 1;
    control[0xba] = 0x30;
    program.code[5].resize(sizeof(shader));
    std::memcpy(program.code[5].data(), shader.data(), sizeof(shader));
    rig.context.CreateProgram(program);
    std::memset(rig.readback + COUNTERS_OFFSET, 0, THREADS * sizeof(u32));

    constexpr std::array<u32, 4> COLOR{0x1111, 0x2222, 0x3333, 0x4444};
    std::vector<u64> list;
    Push(list, VC::Op::BindProgram, VC::BindProgramPayload{program.serial, program.stage_mask});
    const VC::BufferRange counters{BUFFER_POOL_VA + COUNTERS_OFFSET, THREADS * sizeof(u32)};
    Push(list, VC::Op::BindStorageBuffers, VC::BindBuffersPayload{5, 0, 1}, Bytes(counters));
    Push(list, VC::Op::Dispatch, VC::DispatchPayload{1, 1, 1});
    Push(list, VC::Op::Barrier, VC::BarrierPayload{1});
    SetTargets(list, {BlockTarget(20, 0, RGBA16_UINT)});
    ClearColorUint(list, COLOR);
    // The copy reads the blocks, which the renderer's own pass has to bring over first.
    CopyToBuffer(list, 20, BUFFER_POOL_VA);
    // Nothing is bound again.
    Push(list, VC::Op::Dispatch, VC::DispatchPayload{1, 1, 1});
    rig.Run(std::move(list), {20, 22});

    for (u32 thread = 0; thread < THREADS; ++thread) {
        INFO("thread " << thread);
        u32 count = 0;
        std::memcpy(&count, rig.readback + COUNTERS_OFFSET + thread * sizeof(u32), sizeof(count));
        CHECK(count == 2);
    }
    CHECK(Block(rig.readback, 0, 0) == std::array<u16, 4>{0x1111, 0x2222, 0x3333, 0x4444});
    CHECK(Block(rig.readback, 0, 255) == std::array<u16, 4>{0x1111, 0x2222, 0x3333, 0x4444});
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

TEST_CASE("NVN draw: rendering through a block view of a 3D texture writes its slices' blocks",
          "[nvn]") {
    auto vulkan = std::make_unique<HeadlessVulkan>();
    if (!vulkan->device->IsOptimalBcnSupported()) {
        SKIP("the device has no native BC4 images to read the blocks of");
    }
    constexpr s32 BC4 = 0x49;
    constexpr s32 RGBA16_UINT = 0x2C;
    constexpr u32 DEPTH = 64;
    Rig rig{*vulkan};
    VC::TextureDesc bc4 = MakeTexture(21, BC4, 0);
    bc4.target = 2;
    bc4.depth = DEPTH;
    rig.context.CreateTexture(bc4);
    const auto block_target = [&](u32 slice, u32 count) {
        VC::RenderTargetRef ref = SliceTarget(21, slice, count);
        ref.view.set_format = 1;
        ref.view.format = static_cast<u16>(RGBA16_UINT);
        return ref;
    };

    constexpr std::array<u32, 4> Z{0x0101, 0x0202, 0x0303, 0x0404};
    constexpr std::array<u32, 4> A{0x1111, 0x2222, 0x3333, 0x4444};
    constexpr std::array<u32, 4> B{0xA1B2, 0xC3D4, 0xE5F6, 0x0718};
    constexpr std::array<u32, 4> C{0x0F0E, 0x0D0C, 0x0B0A, 0x0908};
    constexpr std::array<u32, 4> D{0x5A5A, 0x6B6B, 0x7C7C, 0x8D8D};
    constexpr std::array<u32, 4> E{0xFFFF, 0x0000, 0xFFFF, 0x0001};
    constexpr std::array<u32, 4> F{0x1234, 0x5678, 0x9ABC, 0xDEF0};
    std::vector<u64> list;
    SetTargets(list, {block_target(0, DEPTH)});
    ClearColorUint(list, Z);
    SetTargets(list, {block_target(0, 1)});
    ClearColorUint(list, A);
    SetTargets(list, {block_target(1, 1)});
    ClearColorUint(list, B);
    SetTargets(list, {block_target(33, 1)});
    ClearColorUint(list, C);
    SetTargets(list, {block_target(63, 1)});
    ClearColorUint(list, D);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{4, 2, 4, 4}));
    ClearColorUint(list, E);
    Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
         Bytes(VC::ScissorRect{0, 0, 16, 16}));
    SetTargets(list, {block_target(40, 2)});
    ClearColorUint(list, F);
    constexpr std::array<u32, 8> SLICES_READ{0, 1, 2, 33, 40, 41, 42, 63};
    for (u32 i = 0; i < SLICES_READ.size(); ++i) {
        VC::CopyBufferTexturePayload copy{};
        copy.buffer = BUFFER_POOL_VA + i * 4096;
        copy.texture = {.serial = 21, .level = 0, .layer = 0};
        copy.region = {0, 0, static_cast<s32>(SLICES_READ[i]), TEX_SIZE, TEX_SIZE, 1};
        Push(list, VC::Op::CopyTextureToBuffer, copy);
    }
    rig.Run(std::move(list), {21});

    const auto words = [](const std::array<u32, 4>& c) {
        return std::array<u16, 4>{static_cast<u16>(c[0]), static_cast<u16>(c[1]),
                                  static_cast<u16>(c[2]), static_cast<u16>(c[3])};
    };
    const std::array<std::array<u32, 4>, 8> expected{A, B, Z, C, F, F, Z, D};
    for (u32 i = 0; i < SLICES_READ.size(); ++i) {
        for (u32 y = 0; y < 16; ++y) {
            for (u32 x = 0; x < 16; ++x) {
                INFO("slice " << SLICES_READ[i] << " block " << x << "," << y);
                const bool scissored = SLICES_READ[i] == 63 && x >= 4 && x < 8 && y >= 2 && y < 6;
                CHECK(Block(rig.readback, i * 4096, y * 16 + x) ==
                      words(scissored ? E : expected[i]));
            }
        }
    }
    const auto stats = rig.context.Stats();
    CHECK(stats.ops_failed == 0);
    CHECK(stats.ops_unsupported == 0);
}

/// A big triangle whose corners come from a storage buffer: a position and two pairs of numbers
static VC::ProgramDesc SlopeVertexProgram(u64 serial) {
    using namespace AmpereExec;
    constexpr u32 storage = VC::StorageBufferBase(VC::ShaderStage::Vertex);
    // ALD of the vertex's number, AST of four components
    constexpr Inst number{{0x7321U | 4U << 16 | 255U << 24, 255U | 0x2fcU << 8, 0, Sched}};
    const auto store = [](u32 address, u32 from) {
        return Inst{{0x7322U | 255U << 24, from | address << 8, 255U | 3U << 10, Sched}};
    };
    std::vector<Inst> code{MovC0(2, storage), MovC0(3, storage + 4), number};
    for (u32 i = 0; i < 5; ++i) {
        code.push_back(Add(4, 4, 4));
    }
    code.push_back(Add(2, 2, 4));
    for (u32 i = 0; i < 8; ++i) {
        code.push_back(Ldg(8 + i, 2, i * 4));
    }
    code.insert(code.end(), {store(0x70, 8), store(0x80, 12), Exit});
    VtxShader::ProgramHeader header{};
    header.common0.sph_type.Assign(1);
    header.common0.shader_type.Assign(1);
    header.vtg.omap_systemb.raw = 0xF0;
    header.vtg.omap_generic_vector[0] = 0xF;
    VC::ProgramDesc program{.serial = serial, .stage_mask = 1};
    program.control[0].resize(0x100);
    program.code[0].resize(0x400);
    const auto put = [&](u32 offset, u32 word) {
        std::memcpy(program.control[0].data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, static_cast<u32>(VC::GraphicsHeaderBytes + code.size() * sizeof(code[0])));
    put(0x40, 0x400);
    put(0x44, 0x400);
    program.control[0][0x4c] = 24;
    std::memcpy(program.code[0].data(), &header, sizeof(header));
    std::memcpy(program.code[0].data() + VC::GraphicsHeaderBytes, code.data(),
                code.size() * sizeof(code[0]));
    return program;
}

/// Samples texture 0 at the first pair of numbers: an array's second layer if it says so. A second
/// target gets the numbers.
static VC::ProgramDesc SampleProgram(u64 serial, bool array = false, u32 targets = 1) {
    using namespace AmpereExec;
    const auto input = [](u32 rd, u32 address) {
        return Inst{{0x7326U | rd << 16 | 255U << 24, 255U, address / 4 | 7U << 17, Sched}};
    };
    // The coordinates, with the layer before them, and TEX.LZ with the handle of the first texture
    const std::array code{Inst{{0x7802U | 4U << 16, 1U, 0x00000f00U, Sched}},
                          input(5, 0x80),
                          input(6, 0x84),
                          Inst{{0x7802U | 7U << 16, 0x3f800000U, 0x00000f00U, Sched}},
                          Inst{{0x7b60U | (array ? 4U : 5U) << 24,
                                (array ? 6U : 255U) | 8U << 8 | 2U << 22 | (array ? 5U : 1U) << 29,
                                2U | 0xFU << 8 | 7U << 17 | 1U << 23, Sched}},
                          Exit};
    VtxShader::ProgramHeader header{};
    header.common0.sph_type.Assign(2);
    header.common0.shader_type.Assign(5);
    header.ps.imap_generic_vector[0].raw = 0xFF;
    header.ps.imap_systemb.raw = 0x30;
    header.ps.omap.target = targets == 2 ? 0xFF : 0xF;
    VC::ProgramDesc program{.serial = serial, .stage_mask = 2};
    program.control[1].resize(0x100);
    program.code[1].resize(0x400);
    const auto put = [&](u32 offset, u32 word) {
        std::memcpy(program.control[1].data() + offset, &word, sizeof(word));
    };
    put(0, VC::ControlMagic);
    put(4, VC::ControlVersion);
    put(0x38, static_cast<u32>(VC::GraphicsHeaderBytes + code.size() * sizeof(code[0])));
    put(0x40, 0x400);
    put(0x44, 0x400);
    program.control[1][0x4c] = 24;
    program.control[1][0x56] = 4;
    put(0x58, 8);
    std::memcpy(program.code[1].data(), &header, sizeof(header));
    std::memcpy(program.code[1].data() + VC::GraphicsHeaderBytes, code.data(),
                code.size() * sizeof(code[0]));
    return program;
}

/// Settings under which a device is made for NVN draws. Another one can lack commands they record.
struct NvnDeviceSettings {
    NvnDeviceSettings() {
        Settings::SetCurrentProgramIsSwitch2(true);
        Settings::SetNvnFallbackReason({});
        Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);
    }
    ~NvnDeviceSettings() {
        Settings::SetCurrentProgramIsSwitch2(switch2);
        Settings::SetNvnFallbackReason(fallback);
        Settings::values.graphics_path.SetValue(path);
    }

    const bool switch2 = Settings::CurrentProgramIsSwitch2();
    const std::string fallback = Settings::GetNvnFallbackReason();
    const Settings::GraphicsPath path = Settings::values.graphics_path.GetValue();
};

/// A depth can only change size on a device that blits it.
static bool ScalesDepth(const HeadlessVulkan& vulkan) {
    return vulkan.device->IsFormatSupported(
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT,
        Vulkan::FormatType::Optimal);
}

static u64 CountOf(const Vulkan::Nvn::Context& context, std::string_view what) {
    std::vector<VC::SinkStat> rows;
    context.CollectStats(rows);
    const auto row = std::ranges::find_if(rows, [&](const VC::SinkStat& stat) {
        return stat.reason.find(what) != std::string::npos;
    });
    return row != rows.end() ? row->count : 0;
}

TEST_CASE("NVN scaled draws sample what their own target had at the guest's size",
          "[nvn][own_target]") {
    const NvnDeviceSettings settings;
    // The first pass isn't scaled, for its second target has levels. The next one is.
    enum class Case {
        Color,
        Layer, ///< It draws in the first layer and samples the second one.
        DepthWritten,
        DepthTested, ///< Without a copy
    };
    const bool scaled = GENERATE(false, true);
    const Case which = GENERATE(Case::Color, Case::Layer, Case::DepthWritten, Case::DepthTested);
    const bool depth = which == Case::DepthWritten || which == Case::DepthTested;
    CAPTURE(scaled, static_cast<int>(which));
    const auto previous = Settings::values.resolution_setup.GetValue();
    const bool asynchronous = Settings::values.use_asynchronous_shaders.GetValue();
    Settings::values.use_asynchronous_shaders.SetValue(false);
    Settings::values.resolution_setup.SetValue(scaled ? Settings::ResolutionSetup::Res2X
                                                      : Settings::ResolutionSetup::Res1X);
    Settings::values.UpdateRescalingInfo(0);
    SCOPE_EXIT {
        Settings::values.use_asynchronous_shaders.SetValue(asynchronous);
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    };
    HeadlessVulkan vulkan;
    if (scaled && depth && !ScalesDepth(vulkan)) {
        SKIP("the device can't scale a depth image");
    }
    FakeMemory memory;
    memory.Add(TEXTURE_POOL_VA, 16_MiB);
    u8* const buffer = memory.Add(BUFFER_POOL_VA, 4_MiB);
    Vulkan::Nvn::Context context{*vulkan.device, vulkan.submit_mutex, nullptr, {}};
    context.SetGuestMemory(&memory);
    context.CreatePool({.serial = 1,
                        .guest_address = TEXTURE_POOL_VA,
                        .size = 16_MiB,
                        .flags = POOL_CPU_NO_ACCESS});
    context.CreatePool(
        {.serial = 2, .guest_address = BUFFER_POOL_VA, .size = 4_MiB, .flags = POOL_CPU_CACHED});
    constexpr u64 COLOR = 10;
    constexpr u64 DEPTH = 11;
    constexpr u64 LEVELS = 12;
    constexpr u64 SAMPLER = 13;
    constexpr u64 VERTEX = 14;
    constexpr u64 FRAGMENT = 15;
    constexpr s32 WIDTH = 512;
    constexpr s32 HEIGHT = 768;
    const auto create = [&](u64 serial, s32 format, u64 offset, s32 levels, s32 layers = 1) {
        VC::TextureDesc desc = MakeTexture(serial, format, offset);
        desc.width = WIDTH;
        desc.height = HEIGHT;
        desc.levels = levels;
        if (layers != 1) {
            desc.target = static_cast<s32>(Vulkan::Nvn::TexTarget::Dim2DArray);
            desc.depth = layers;
        }
        context.CreateTexture(desc);
    };
    create(COLOR, 0x25, 0, 1, which == Case::Layer ? 2 : 1);
    create(DEPTH, 0x34, 4_MiB, 1);
    create(LEVELS, 0x25, 10_MiB, 3);
    VC::SamplerDesc sampler{};
    sampler.wrap_s = sampler.wrap_t = sampler.wrap_r = 7;
    sampler.serial = SAMPLER;
    context.CreateSampler(sampler);
    context.CreateProgram(SlopeVertexProgram(VERTEX));
    context.CreateProgram(SampleProgram(FRAGMENT, which == Case::Layer));
    constexpr u64 CORNERS = 3_MiB;
    const std::array<float, 24> corners{-1, -1, 0.5f, 1, 0, 0, 0, 0, //
                                        3,  -1, 0.5f, 1, 2, 0, 0, 0, //
                                        -1, 3,  0.5f, 1, 0, 2, 0, 0};
    std::memcpy(buffer + CORNERS, corners.data(), sizeof(corners));
    using DepthStencil = VideoCommon::Nvn::DepthStencilState;
    u64 state = DepthStencil::WithDepthTestEnable(DepthStencil::Defaults(), depth);
    if (depth) {
        state = DepthStencil::WithDepthFunc(state, 8); // Always
    }
    state = DepthStencil::WithDepthWriteEnable(state, which == Case::DepthWritten);
    const auto layer = [&](u32 index) {
        VC::RenderTargetRef target = Target(COLOR);
        if (which == Case::Layer) {
            target.texture.layer = index;
            target.view.set_layers = 1;
            target.view.nlayers = 1;
        }
        return target;
    };
    const auto copies_up = [&] { return CountOf(context, "upscale blits"); };
    const std::vector<u64> kept{2, COLOR, DEPTH, LEVELS, SAMPLER, VERTEX, FRAGMENT};
    std::vector<u64> list;
    u64 seq = 0;
    for (u32 frame = 0; frame < 3; ++frame) {
        CAPTURE(frame);
        const float value = 0.2f * static_cast<float>(frame + 1);
        list.clear();
        Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
             Bytes(VC::ScissorRect{0, 0, WIDTH, HEIGHT}));
        Push(list, VC::Op::SetViewports, VC::SetViewportsPayload{0, 1},
             Bytes(VC::ViewportRect{0, 0, static_cast<f32>(WIDTH), static_cast<f32>(HEIGHT)}));
        if (depth) {
            SetTargets(list, {Target(LEVELS)}, Target(DEPTH));
            Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{value, 1, 0, 0});
            SetTargets(list, {Target(COLOR)}, Target(DEPTH));
        } else {
            SetTargets(list, {layer(1), Target(LEVELS)});
            ClearColor(list, {value, 0, 0, 1});
            SetTargets(list, {layer(0)});
        }
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{VERTEX, 1});
        Push(list, VC::Op::BindProgram, VC::BindProgramPayload{FRAGMENT, 2});
        Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{1, 0, 1},
             Bytes(u64{1} | 1ULL << 20));
        Push(list, VC::Op::BindState,
             VC::BindStatePayload{static_cast<u32>(VC::StateKind::DepthStencil), 8}, Bytes(state));
        Push(list, VC::Op::BindStorageBuffers, VC::BindBuffersPayload{.stage = 0, .count = 1},
             Bytes(VC::BufferRange{BUFFER_POOL_VA + CORNERS, 256}));
        Push(list, VC::Op::Draw, VC::DrawPayload{.mode = 4, .count = 3, .instance_count = 1});
        VC::CopyBufferTexturePayload copy{};
        copy.buffer = BUFFER_POOL_VA;
        copy.texture = {.serial = COLOR, .level = 0, .layer = 0};
        copy.region = {0, 0, 0, WIDTH, HEIGHT, 1};
        Push(list, VC::Op::CopyTextureToBuffer, copy);
        PushEnd(list);
        auto submission = MakeSubmission(++seq, list, kept);
        submission.texture_pool_snapshot = VC::IdSnapshot{
            std::make_shared<const std::vector<u64>>(std::vector<u64>{0, depth ? DEPTH : COLOR})};
        submission.sampler_pool_snapshot =
            VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, SAMPLER})};
        const u64 before = copies_up();
        context.Submit(std::move(submission));
        context.Present({.seq = ++seq});
        REQUIRE(context.Wait(seq, 20s));
        if (scaled) {
            // Of what the first pass drew, whether it's done for the copy or for the pass
            CHECK(copies_up() - before == 1);
        }
        const s32 expected = static_cast<s32>(value * 255.0f + 0.5f);
        s32 right = 0;
        for (s32 i = 0; i < WIDTH * HEIGHT; ++i) {
            right += std::abs(buffer[i * 4] - expected) <= 1;
        }
        CAPTURE(expected, static_cast<int>(buffer[0]));
        CHECK(right == WIDTH * HEIGHT);
    }
    CHECK(context.Stats().ops_failed == 0);
    CHECK(context.Stats().ops_unsupported == 0);
}

/// Depth alone, colour over it, more of both, a copy of the depth made by a draw, a half-size pass
/// with two colours and a depth that it writes with "always", and passes that sample all of that.
/// The passes in the mask have another target, with levels, so they aren't scaled. Gives the
/// pictures of two frames.
static std::vector<std::vector<u8>> RunDepthChain(u32 unscaled) {
    HeadlessVulkan vulkan;
    FakeMemory memory;
    memory.Add(TEXTURE_POOL_VA, 32_MiB);
    u8* const buffer = memory.Add(BUFFER_POOL_VA, 16_MiB);
    Vulkan::Nvn::Context context{*vulkan.device, vulkan.submit_mutex, nullptr, {}};
    context.SetGuestMemory(&memory);
    context.CreatePool({.serial = 1,
                        .guest_address = TEXTURE_POOL_VA,
                        .size = 32_MiB,
                        .flags = POOL_CPU_NO_ACCESS});
    context.CreatePool(
        {.serial = 2, .guest_address = BUFFER_POOL_VA, .size = 16_MiB, .flags = POOL_CPU_CACHED});
    enum : u64 {
        SOURCE = 10,
        SCENE,
        DEPTH,
        LINEAR,
        HALF,
        HALF_TOO,
        HALF_DEPTH,
        SHOWN,
        LEVELS,
        HALF_LEVELS,
        END
    };
    constexpr u64 SAMPLER = 30;
    constexpr u64 VERTEX = 31;
    constexpr u64 ONE = 32;
    constexpr u64 TWO = 33;
    constexpr s32 W = 512;
    constexpr s32 H = 768;
    const auto create = [&](u64 serial, s32 format, s32 width, s32 height, u64 offset,
                            s32 levels = 1) {
        VC::TextureDesc desc = MakeTexture(serial, format, offset);
        desc.levels = levels;
        desc.width = width;
        desc.height = height;
        context.CreateTexture(desc);
    };
    create(SOURCE, 0x25, 64, 64, 0);
    create(SCENE, 0x25, W, H, 2_MiB);
    create(DEPTH, 0x34, W, H, 6_MiB);
    create(LINEAR, 0x25, W, H, 10_MiB);
    create(HALF, 0x25, W / 2, H / 2, 14_MiB);
    create(HALF_TOO, 0x25, W / 2, H / 2, 16_MiB);
    create(HALF_DEPTH, 0x34, W / 2, H / 2, 18_MiB);
    create(SHOWN, 0x25, W, H, 20_MiB);
    create(LEVELS, 0x25, W, H, 24_MiB, 3);
    create(HALF_LEVELS, 0x25, W / 2, H / 2, 28_MiB, 3);
    VC::SamplerDesc sampler{};
    sampler.wrap_s = sampler.wrap_t = sampler.wrap_r = 7;
    sampler.serial = SAMPLER;
    context.CreateSampler(sampler);
    context.CreateProgram(SlopeVertexProgram(VERTEX));
    context.CreateProgram(SampleProgram(ONE));
    context.CreateProgram(SampleProgram(TWO, false, 2));
    constexpr u64 CORNERS = 12_MiB;
    const auto corners = [&](u32 at, float a, float b, float c) {
        const std::array<float, 24> words{-1, -1, a, 1, 0, 0, 0, 0, //
                                          3,  -1, b, 1, 2, 0, 0, 0, //
                                          -1, 3,  c, 1, 0, 2, 0, 0};
        std::memcpy(buffer + CORNERS + at * 256, words.data(), sizeof(words));
    };
    u64 seq = 0;
    std::vector<std::vector<u8>> pictures;
    for (u32 frame = 0; frame < 2; ++frame) {
        const float moved = 0.1f * static_cast<float>(frame);
        // Far enough from each other for a depth that was copied between the sizes
        corners(frame * 4, 0.2f + moved, 0.8f, 0.6f);
        corners(frame * 4 + 1, 0.15f + moved, 0.75f, 0.55f);
        corners(frame * 4 + 2, 0.1f, 0.3f + moved, 0.2f);
        corners(frame * 4 + 3, 0.05f, 0.25f + moved, 0.15f);
        std::vector<u64> list;
        const auto area = [&](s32 x, s32 y, s32 width, s32 height) {
            Push(list, VC::Op::SetScissors, VC::SetScissorsPayload{0, 1},
                 Bytes(VC::ScissorRect{x, y, width, height}));
        };
        const auto view = [&](s32 width, s32 height) {
            Push(list, VC::Op::SetViewports, VC::SetViewportsPayload{0, 1},
                 Bytes(VC::ViewportRect{0, 0, static_cast<f32>(width), static_cast<f32>(height)}));
            area(0, 0, width, height);
        };
        const auto draw = [&](u32 func, bool write, u32 slope, u64 fragment, u64 texture) {
            using State = VideoCommon::Nvn::DepthStencilState;
            u64 state = State::WithDepthTestEnable(State::Defaults(), func != 0);
            if (func != 0) {
                state = State::WithDepthFunc(state, func);
            }
            state = State::WithDepthWriteEnable(state, write);
            Push(list, VC::Op::BindState,
                 VC::BindStatePayload{static_cast<u32>(VC::StateKind::DepthStencil), 8},
                 Bytes(state));
            Push(list, VC::Op::BindProgram, VC::BindProgramPayload{VERTEX, 1});
            Push(list, VC::Op::BindProgram, VC::BindProgramPayload{fragment, 2});
            Push(list, VC::Op::BindStorageBuffers, VC::BindBuffersPayload{.stage = 0, .count = 1},
                 Bytes(VC::BufferRange{BUFFER_POOL_VA + CORNERS + (frame * 4 + slope) * 256, 256}));
            Push(list, VC::Op::BindTextures, VC::BindHandlesPayload{1, 0, 1},
                 Bytes(u64{texture} | 1ULL << 20));
            Push(list, VC::Op::Draw, VC::DrawPayload{.mode = 4, .count = 3, .instance_count = 1});
        };
        u32 pass = 0;
        const auto targets = [&](std::vector<VC::RenderTargetRef> colors,
                                 std::optional<VC::RenderTargetRef> depth, u64 levels) {
            if ((unscaled >> pass++ & 1) != 0) {
                colors.push_back(Target(levels));
            }
            SetTargets(list, colors, depth);
        };
        constexpr u32 LESS = 2;
        constexpr u32 LESS_OR_EQUAL = 4;
        constexpr u32 ALWAYS = 8;
        if (frame == 0) {
            SetTargets(list, {Target(SOURCE)});
            view(64, 64);
            ClearColor(list, {1, 0, 0, 1});
            SetTargets(list, {Target(HALF)});
            view(W / 2, H / 2);
            ClearColor(list, {0, 1, 0, 1});
        }
        view(W, H);
        targets({Target(SCENE)}, std::nullopt, LEVELS);
        ClearColor(list, {0, 0, 1, 1});
        targets({}, Target(DEPTH), LEVELS);
        Push(list, VC::Op::ClearDepthStencil, VC::ClearDepthStencilPayload{1.0f, 1, 0, 0});
        draw(LESS, true, 0, 0, SOURCE);
        targets({Target(SCENE)}, Target(DEPTH), LEVELS);
        draw(LESS_OR_EQUAL, false, 1, ONE, SOURCE);
        targets({}, Target(DEPTH), LEVELS);
        area(0, 0, W, H / 2);
        draw(LESS, true, 2, 0, SOURCE);
        view(W, H);
        targets({Target(LINEAR)}, std::nullopt, LEVELS);
        draw(0, false, 0, ONE, DEPTH);
        // It samples the depth that it tests.
        targets({Target(SCENE)}, Target(DEPTH), LEVELS);
        area(W / 2, 0, W / 2, H);
        draw(LESS, false, 3, ONE, DEPTH);
        view(W / 2, H / 2);
        targets({Target(HALF), Target(HALF_TOO)}, Target(HALF_DEPTH), HALF_LEVELS);
        draw(ALWAYS, true, 0, TWO, LINEAR);
        // Its own target
        targets({Target(HALF)}, Target(HALF_DEPTH), HALF_LEVELS);
        area(0, 0, W / 4, H / 2);
        draw(LESS_OR_EQUAL, false, 1, ONE, HALF);
        view(W, H);
        targets({Target(SHOWN)}, std::nullopt, LEVELS);
        draw(0, false, 0, ONE, HALF);
        area(0, 0, W / 2, H / 2);
        draw(0, false, 0, ONE, HALF_DEPTH);
        const std::array outs{std::pair{SCENE, 0}, std::pair{LINEAR, 0}, std::pair{HALF, 1},
                              std::pair{HALF_TOO, 1}, std::pair{SHOWN, 0}};
        for (u32 i = 0; i < outs.size(); ++i) {
            VC::CopyBufferTexturePayload copy{};
            copy.buffer = BUFFER_POOL_VA + i * 2_MiB;
            copy.texture = {.serial = outs[i].first, .level = 0, .layer = 0};
            copy.region = {0, 0, 0, W >> outs[i].second, H >> outs[i].second, 1};
            Push(list, VC::Op::CopyTextureToBuffer, copy);
        }
        PushEnd(list);
        std::vector<u64> kept{2, SAMPLER, VERTEX, ONE, TWO};
        std::vector<u64> ids(END, 0);
        for (u64 serial = SOURCE; serial < END; ++serial) {
            kept.push_back(serial);
            ids[serial] = serial;
        }
        auto submission = MakeSubmission(++seq, std::move(list), kept);
        submission.texture_pool_snapshot =
            VC::IdSnapshot{std::make_shared<const std::vector<u64>>(ids)};
        submission.sampler_pool_snapshot =
            VC::IdSnapshot{std::make_shared<const std::vector<u64>>(std::vector<u64>{0, SAMPLER})};
        const u64 before = CountOf(context, "passes drawn at the scaled size");
        context.Submit(std::move(submission));
        context.Present({.seq = ++seq});
        REQUIRE(context.Wait(seq, 20s));
        const u64 drawn = CountOf(context, "passes drawn at the scaled size") - before;
        if (unscaled == 0) {
            CHECK(drawn >= 3);
        } else if (unscaled == 511) {
            CHECK(drawn == (frame == 0 ? 1 : 0)); // The first clear isn't one of the nine.
        }
        for (u32 i = 0; i < outs.size(); ++i) {
            const u8* const from = buffer + i * 2_MiB;
            pictures.emplace_back(from, from + (W * H * 4 >> outs[i].second * 2));
        }
    }
    CHECK(context.Stats().ops_failed == 0);
    CHECK(context.Stats().ops_unsupported == 0);
    return pictures;
}

static void CheckDepthChain(std::span<const u32> masks) {
    const NvnDeviceSettings settings;
    const auto previous = Settings::values.resolution_setup.GetValue();
    const bool asynchronous = Settings::values.use_asynchronous_shaders.GetValue();
    Settings::values.use_asynchronous_shaders.SetValue(false);
    Settings::values.resolution_setup.SetValue(Settings::ResolutionSetup::Res2X);
    Settings::values.UpdateRescalingInfo(0);
    SCOPE_EXIT {
        Settings::values.use_asynchronous_shaders.SetValue(asynchronous);
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    };
    const auto expected = RunDepthChain(0);
    for (const u32 mask : masks) {
        const auto found = RunDepthChain(mask);
        for (u32 i = 0; i < found.size(); ++i) {
            const s32 width = expected[i].size() == 512 * 768 * 4 ? 512 : 256;
            const s32 height = width * 3 / 2;
            u32 bad = 0;
            s32 worst = 0;
            for (s32 y = 0; y < height; ++y) {
                for (s32 x = 0; x < width; ++x) {
                    // The areas' edges are in the middle.
                    if (std::abs(x - width / 2) < 8 || std::abs(y - height / 2) < 8) {
                        continue;
                    }
                    s32 most = 0;
                    for (s32 c = 0; c < 4; ++c) {
                        const s32 at = (y * width + x) * 4 + c;
                        most = (std::max)(most, std::abs(found[i][at] - expected[i][at]));
                    }
                    worst = (std::max)(worst, most);
                    bad += most > 6;
                }
            }
            CAPTURE(mask, i, worst);
            CHECK(bad == 0);
        }
    }
}

TEST_CASE("NVN passes over one depth give the same pictures whichever of them are scaled",
          "[nvn][own_target]") {
    static constexpr std::array<u32, 10> MASKS{74, 111, 333, 370, 511, 1, 36, 148, 257, 292};
    CheckDepthChain(MASKS);
}

TEST_CASE("NVN passes over one depth: every way of scaling them", "[.][nvn_every_own_target]") {
    const u32 part = GENERATE(range(0U, 16U));
    std::vector<u32> masks;
    for (u32 mask = part; mask < 512; mask += 16) {
        masks.push_back(mask);
    }
    CheckDepthChain(masks);
}
