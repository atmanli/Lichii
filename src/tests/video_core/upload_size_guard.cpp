// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/engine_upload.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace {

// BEGIN rasterizer boilerplate
class RecordingRasterizer final : public VideoCore::RasterizerInterface {
public:
    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&&) override {}
    void SyncOperation(std::function<void()>&&) override {}
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t copy_size, std::span<const u8> data) override {
        // Read every byte so an upload that runs past its buffer is an ASan error.
        for (const u8 byte : data) {
            checksum += byte;
        }
        ++calls;
        bytes += copy_size;
    }

    u64 checksum{};
    size_t calls{};
    size_t bytes{};
};
// END rasterizer boilerplate

using Tegra::Engines::Upload::Registers;
using Tegra::Engines::Upload::State;

struct Fixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    RecordingRasterizer rasterizer;
    Registers regs{};
    State state{memory, regs};

    Fixture() {
        memory.BindRasterizer(&rasterizer);
        state.BindRasterizer(&rasterizer);
    }
};

} // namespace

TEST_CASE("Inline upload copies each line of a well formed linear upload", "[video_core]") {
    Fixture f;
    f.regs.line_length_in = 8;
    f.regs.line_count = 2;
    f.regs.dest.pitch = 8;
    f.state.ProcessExec(true);
    const std::vector<u32> data{1, 2, 3, 4};
    f.state.ProcessData(data.data(), data.size());
    REQUIRE(f.rasterizer.calls == 2);
    REQUIRE(f.rasterizer.bytes == 16);
}

TEST_CASE("Inline upload size products that wrap 32 bits copy nothing", "[video_core]") {
    Fixture f;
    // 0x10000 * 0x10001 is 0x1'0001'0000: the low 32 bits are 0x10000.
    f.regs.line_length_in = 0x10000;
    f.regs.line_count = 0x10001;
    f.regs.dest.pitch = 0x10000;
    f.state.ProcessExec(true);
    REQUIRE(f.state.GetUploadSize() == 0);
    f.state.ProcessData(0x12345678u, true);
    REQUIRE(f.rasterizer.calls == 0);
}

TEST_CASE("Inline upload data shorter than the lines it describes copies nothing", "[video_core]") {
    Fixture f;
    f.regs.line_length_in = 8;
    f.regs.line_count = 2;
    f.regs.dest.pitch = 8;
    f.state.ProcessExec(true);
    // One word where two lines of two words are described.
    const std::vector<u32> data{1};
    f.state.ProcessData(data.data(), data.size());
    REQUIRE(f.rasterizer.calls == 0);
}
