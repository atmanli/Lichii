// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "common/literals.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/util.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

using Clock = std::chrono::steady_clock;
using namespace Common::Literals;

// Sets an environment variable for the lifetime of the object, then puts the old value back.
class ScopedEnv {
public:
    ScopedEnv(const char* name_, const char* value) : name{name_} {
        if (const char* const old = std::getenv(name)) {
            had_value = true;
            previous = old;
        }
        Set(value);
    }
    ~ScopedEnv() {
        Set(had_value ? previous.c_str() : nullptr);
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    void Set(const char* value) {
#ifdef _WIN32
        _putenv_s(name, value != nullptr ? value : "");
#else
        if (value != nullptr) {
            setenv(name, value, 1);
        } else {
            unsetenv(name);
        }
#endif
    }

    const char* name;
    bool had_value{};
    std::string previous;
};

VideoCommon::ImageInfo MakeAstcInfo(u32 width, u32 height) {
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {width, height, 1};
    info.block = {0, 4, 0};
    info.resources.levels = 1;
    info.resources.layers = 1;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    return info;
}

// The Vulkan objects TextureCacheRuntime needs, on one device.
struct RuntimeFixture {
    explicit RuntimeFixture(const Vulkan::Device& device_)
        : device{device_}, allocator{device}, scheduler{device, state_tracker},
          pool{device, allocator, scheduler}, descriptor_pool{device, scheduler},
          render_passes{device}, blit{device, scheduler, state_tracker, descriptor_pool},
          queue{device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE},
          runtime{device, scheduler, allocator, pool, blit, render_passes, descriptor_pool,
                  queue} {}

    const Vulkan::Device& device;
    Vulkan::MemoryAllocator allocator;
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler;
    Vulkan::StagingBufferPool pool;
    Vulkan::DescriptorPool descriptor_pool;
    Vulkan::RenderPassCache render_passes;
    Vulkan::BlitImageHelper blit;
    Vulkan::ComputePassDescriptorQueue queue;
    Vulkan::TextureCacheRuntime runtime;
};

struct BurstResult {
    std::vector<std::vector<u8>> outputs;
    u64 ticks{};
    double cpu_ms{};
};

// Decodes 25 ASTC textures in a row. With tick_each, TickFrame() after every texture submits
// it at once, which is the batch of 1. Without it, the decodes share submits of 8 and
// TickFrame() at the end of the burst submits the rest.
BurstResult RunBurst(RuntimeFixture& f, u32 count, u32 dim, bool tick_each, u32 seed) {
    const VideoCommon::ImageInfo info = MakeAstcInfo(dim, dim);
    const auto swizzles = VideoCommon::FullUploadSwizzles(info);
    const auto copies = VideoCommon::FullDownloadCopies(info);
    std::mt19937 rng{seed};

    std::vector<Vulkan::Image> images;
    std::vector<Vulkan::StagingBufferRef> inputs;
    for (u32 i = 0; i < count; ++i) {
        images.emplace_back(f.runtime, info, 0x10000 + i * 0x10000, 0x10000 + i * 0x10000);
        REQUIRE_FALSE(images.back().OutOfMemory());
        inputs.push_back(f.runtime.UploadStagingBuffer(info.layer_stride, true));
        for (size_t b = 0; b < info.layer_stride; ++b) {
            inputs.back().mapped_span[b] = static_cast<u8>(rng());
        }
    }
    f.scheduler.Finish();

    BurstResult result;
    const u64 tick_before = f.scheduler.CurrentTick();
    const auto start = Clock::now();
    for (u32 i = 0; i < count; ++i) {
        f.runtime.AccelerateImageUpload(images[i], inputs[i], swizzles, 0, 0);
        if (tick_each) {
            f.runtime.TickFrame();
        }
    }
    f.runtime.TickFrame();
    result.cpu_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    result.ticks = f.scheduler.CurrentTick() - tick_before;
    f.scheduler.Finish();

    size_t bytes = 0;
    for (const auto& copy : copies) {
        bytes = (std::max)(bytes, copy.buffer_offset + copy.buffer_size);
    }
    for (u32 i = 0; i < count; ++i) {
        auto out = f.runtime.DownloadStagingBuffer(bytes, true);
        images[i].DownloadMemory(out, copies);
        f.scheduler.Finish();
        result.outputs.emplace_back(out.mapped_span.begin(), out.mapped_span.begin() + bytes);
        f.runtime.FreeDeferredStagingBuffer(out);
    }
    for (auto& input : inputs) {
        f.runtime.FreeDeferredStagingBuffer(input);
    }
    f.scheduler.Finish();
    return result;
}

} // Anonymous namespace

// capy-ai review of #3707: before 8 decodes are queued, their staging maps sit in the open tick,
// which the pool's recovery (#1993) does not submit. With no memory left and the stream buffer
// full, TryRequest returns empty. UploadStagingBuffer now submits the pending decodes and
// retries TryRequest once, throwing std::bad_alloc if the retry also comes back empty.
TEST_CASE("ASTC batch: a staging upload out of memory submits the pending decodes",
          "[astc_batch_staging]") {
    // Small card: device-local heaps limited to 256 MiB, read when the device is made.
    const ScopedEnv vram_limit{"EDEN_NX2_VRAM_LIMIT_MIB", "256"};
    const VideoCore::Tests::VulkanTestDevice test;
    if (test.device->IsOptimalAstcSupported()) {
        SKIP("Device supports native optimal ASTC; accelerated decode path is not used");
    }
    RuntimeFixture f(*test.device);
    auto& runtime = f.runtime;

    // Dedicated staging buffers of 8 MiB (deferred: never taken from the stream buffer) until
    // the device is out of memory. Capped so a device the limit does not reach cannot eat RAM.
    constexpr size_t big = 8_MiB;
    constexpr size_t fill_cap = 2_GiB;
    std::vector<Vulkan::StagingBufferRef> fillers;
    bool exhausted = false;
    while (fillers.size() * big < fill_cap) {
        try {
            fillers.push_back(runtime.UploadStagingBuffer(big, true));
        } catch (const std::bad_alloc&) {
            exhausted = true;
            break;
        }
    }
    if (!exhausted) {
        for (auto& filler : fillers) {
            runtime.FreeDeferredStagingBuffer(filler);
        }
        SKIP("Staging memory could not be exhausted on this device");
    }
    REQUIRE(fillers.size() >= 2);
    for (auto& filler : fillers) {
        runtime.FreeDeferredStagingBuffer(filler);
    }
    f.scheduler.Finish();
    // Take them back, all but one 8 MiB buffer.
    const size_t refill = fillers.size() - 1;
    fillers.clear();
    for (size_t i = 0; i < refill; ++i) {
        fillers.push_back(runtime.UploadStagingBuffer(big, true));
    }

    // Stream buffer full: 1 MiB uploads until one no longer comes from it.
    std::vector<Vulkan::StagingBufferRef> stream_fill;
    bool stream_full = false;
    for (int i = 0; i < 4096 && !stream_full; ++i) {
        try {
            stream_fill.push_back(f.pool.Request(1_MiB, Vulkan::MemoryUsage::Upload, false));
            stream_full = stream_fill.back().buffer != f.pool.StreamBuf();
        } catch (const Vulkan::vk::Exception&) {
            stream_full = true;
        }
    }
    REQUIRE(stream_full);

    // The last 8 MiB buffer takes the ASTC input of a regular upload (not deferred).
    const VideoCommon::ImageInfo info = MakeAstcInfo(64, 64);
    Vulkan::Image image(runtime, info, 0x10000, 0x10000);
    REQUIRE_FALSE(image.OutOfMemory());
    auto input = runtime.UploadStagingBuffer(big, false);
    REQUIRE(input.buffer != f.pool.StreamBuf());
    std::mt19937 rng{7};
    for (size_t b = 0; b < info.layer_stride; ++b) {
        input.mapped_span[b] = static_cast<u8>(rng());
    }
    const u64 tick_before_decode = f.scheduler.CurrentTick();
    runtime.AccelerateImageUpload(image, input, VideoCommon::FullUploadSwizzles(info), 0, 0);
    // One decode, fewer than 8: still recorded in the open tick.
    REQUIRE(f.scheduler.CurrentTick() == tick_before_decode);

    // The next upload finds no memory and no room in the stream buffer.
    std::optional<Vulkan::StagingBufferRef> second;
    REQUIRE_NOTHROW(second = runtime.UploadStagingBuffer(big, false));
    REQUIRE(second.has_value());
    CHECK(second->buffer != VK_NULL_HANDLE);
    CHECK(second->mapped_span.size() >= big);
    CHECK(f.scheduler.CurrentTick() > tick_before_decode);

    // With no pending ASTC decodes left and all dedicated staging slots occupied (deferred uploads
    // never use the stream buffer), both TryRequest attempts return empty and UploadStagingBuffer
    // throws std::bad_alloc.
    if (second->buffer == f.pool.StreamBuf()) {
        fillers.push_back(runtime.UploadStagingBuffer(big, true));
    }
    REQUIRE_THROWS_AS(runtime.UploadStagingBuffer(big, true), std::bad_alloc);

    for (auto& filler : fillers) {
        runtime.FreeDeferredStagingBuffer(filler);
    }
    f.scheduler.Finish();
}

TEST_CASE("ASTC batch: a burst of 25 decodes matches one submit per texture with fewer submits",
          "[astc_batch_staging]") {
    const VideoCore::Tests::VulkanTestDevice test;
    if (test.device->IsOptimalAstcSupported()) {
        SKIP("Device supports native optimal ASTC; accelerated decode path is not used");
    }
    RuntimeFixture f(*test.device);

    for (const u32 dim : {64U, 256U}) {
        for (u32 repeat = 0; repeat < 3; ++repeat) {
            const BurstResult one = RunBurst(f, 25, dim, true, 11 + repeat);
            const BurstResult eight = RunBurst(f, 25, dim, false, 11 + repeat);
            REQUIRE(one.outputs.size() == 25);
            REQUIRE(eight.outputs.size() == 25);
            size_t nonzero = 0;
            for (const auto& output : one.outputs) {
                nonzero += static_cast<size_t>(
                    std::count_if(output.begin(), output.end(), [](u8 b) { return b != 0; }));
            }
            REQUIRE(nonzero > 0);
            for (size_t i = 0; i < one.outputs.size(); ++i) {
                REQUIRE(one.outputs[i] == eight.outputs[i]);
            }
            REQUIRE(one.ticks == 25);
            REQUIRE(eight.ticks < one.ticks);
            REQUIRE(eight.ticks == 4);
        }
    }
}

// CodeRabbit review of #3707: another path (Scheduler::Flush or Finish) can submit the tick that
// owns queued decodes. The batch counters must not keep counting those submitted decodes, and
// FlushPending() must not take unrelated commands recorded since then for pending ASTC work.
TEST_CASE("ASTC batch: decodes submitted by another path leave the batch counters",
          "[astc_batch_staging]") {
    const VideoCore::Tests::VulkanTestDevice test;
    if (test.device->IsOptimalAstcSupported()) {
        SKIP("Device supports native optimal ASTC; accelerated decode path is not used");
    }
    RuntimeFixture f(*test.device);
    const VideoCommon::ImageInfo info = MakeAstcInfo(64, 64);
    const auto swizzles = VideoCommon::FullUploadSwizzles(info);
    std::mt19937 rng{5};
    std::vector<Vulkan::Image> images;
    std::vector<Vulkan::StagingBufferRef> inputs;
    for (u32 i = 0; i < 9; ++i) {
        images.emplace_back(f.runtime, info, 0x10000 + i * 0x10000, 0x10000 + i * 0x10000);
        REQUIRE_FALSE(images.back().OutOfMemory());
        inputs.push_back(f.runtime.UploadStagingBuffer(info.layer_stride, true));
        for (size_t b = 0; b < info.layer_stride; ++b) {
            inputs.back().mapped_span[b] = static_cast<u8>(rng());
        }
    }
    f.scheduler.Finish();

    // Seven decodes, fewer than 8: recorded in the open tick.
    const u64 tick_before = f.scheduler.CurrentTick();
    for (u32 i = 0; i < 7; ++i) {
        f.runtime.AccelerateImageUpload(images[i], inputs[i], swizzles, 0, 0);
    }
    REQUIRE(f.scheduler.CurrentTick() == tick_before);

    // Another path submits them, then records unrelated work.
    f.scheduler.Flush();
    const u64 tick_after_flush = f.scheduler.CurrentTick();
    REQUIRE(tick_after_flush == tick_before + 1);
    f.scheduler.Record([](Vulkan::vk::CommandBuffer) {});

    // Nothing of the ASTC batch is pending: TickFrame must not submit the unrelated command.
    f.runtime.TickFrame();
    CHECK(f.scheduler.CurrentTick() == tick_after_flush);

    // The eighth decode overall is the first of a new batch: it must not submit.
    f.runtime.AccelerateImageUpload(images[7], inputs[7], swizzles, 0, 0);
    CHECK(f.scheduler.CurrentTick() == tick_after_flush);

    // Left pending, that decode is submitted by the next TickFrame.
    f.runtime.TickFrame();
    CHECK(f.scheduler.CurrentTick() == tick_after_flush + 1);

    for (auto& input : inputs) {
        f.runtime.FreeDeferredStagingBuffer(input);
    }
    f.scheduler.Finish();
}
