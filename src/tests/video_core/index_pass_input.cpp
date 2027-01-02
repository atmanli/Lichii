// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/quad_index_table.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

using Vulkan::MakeQuadIndexInput;
using Vulkan::QuadCount;
using IndexFormat = Tegra::Engines::Maxwell3D::Regs::IndexFormat;

namespace {

constexpr u32 BUFFER_SIZE = 16384;

/// The index in the input at `position`. Never zero, and 0xFF among them.
u32 IndexValue(u32 position) {
    return position * 7 % 255 + 1;
}

/// What the passes need, and buffers to give them their input and to read their output.
struct Passes {
    Passes() {
        // Memory a pass gets without writing it must not hold what a test expects: go once around
        // the stream buffer
        constexpr size_t chunk = 64 * 1024; // The ring gives no more than a sixteenth of its size
        std::optional<VkDeviceSize> last_offset;
        while (true) {
            const auto stream = staging_pool.Request(chunk, Vulkan::MemoryUsage::Upload);
            std::memset(stream.mapped_span.data(), 0xA5, stream.mapped_span.size());
            if (last_offset && stream.offset <= *last_offset) {
                break;
            }
            last_offset = stream.offset;
            scheduler.Finish();
        }
        scheduler.Finish();
    }

    ~Passes() {
        scheduler.Finish();
    }

    Vulkan::vk::Buffer MakeBuffer(VkBufferUsageFlags usage, Vulkan::MemoryUsage memory) {
        return allocator.CreateBuffer(
            VkBufferCreateInfo{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = BUFFER_SIZE,
                .usage = usage,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            memory);
    }

    /// Writes an index buffer of `size` bytes at `offset`, with other indices after it.
    void WriteInput(u32 offset, u32 size, u32 index_shift) {
        const auto mapped = input.Mapped();
        std::memset(mapped.data(), 0xEE, mapped.size());
        for (u32 position = 0; position < size >> index_shift; ++position) {
            const u32 value = IndexValue(position);
            std::memcpy(mapped.data() + offset + (position << index_shift), &value,
                        size_t{1} << index_shift);
        }
        input.Flush();
    }

    /// Fills the staging buffer a pass is going to take for `size` bytes.
    VkBuffer FillStaging(size_t size) {
        const auto staging = staging_pool.Request(size, Vulkan::MemoryUsage::DeviceLocal);
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([dst = staging.buffer](Vulkan::vk::CommandBuffer cmdbuf) {
            cmdbuf.FillBuffer(dst, 0, VK_WHOLE_SIZE, 0xA5A5A5A5);
        });
        scheduler.Finish();
        return staging.buffer;
    }

    template <typename T>
    std::vector<T> Read(std::pair<VkBuffer, VkDeviceSize> source, size_t count) {
        const VkBufferCopy copy{
            .srcOffset = source.second,
            .dstOffset = 0,
            .size = count * sizeof(T),
        };
        REQUIRE(copy.size <= BUFFER_SIZE);
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record(
            [src = source.first, dst = *output, copy](Vulkan::vk::CommandBuffer cmdbuf) {
                static constexpr VkMemoryBarrier to_copy{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                };
                static constexpr VkMemoryBarrier to_host{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, to_copy);
                cmdbuf.CopyBuffer(src, dst, copy);
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                       0, to_host);
            });
        scheduler.Finish();
        output.Invalidate();
        std::vector<T> result(count);
        std::memcpy(result.data(), output.Mapped().data(), count * sizeof(T));
        return result;
    }

    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device = *test.device;
    Vulkan::MemoryAllocator allocator{device};
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler{device, state_tracker};
    Vulkan::StagingBufferPool staging_pool{device, allocator, scheduler, nullptr, 16};
    Vulkan::DescriptorPool descriptor_pool{device, scheduler};
    Vulkan::ComputePassDescriptorQueue queue{
        device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::vk::Buffer input =
        MakeBuffer(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Vulkan::MemoryUsage::Upload);
    Vulkan::vk::Buffer output =
        MakeBuffer(VK_BUFFER_USAGE_TRANSFER_DST_BIT, Vulkan::MemoryUsage::Download);
};

} // Anonymous namespace

TEST_CASE("Quad index inputs end with the index buffer", "[index_pass_input]") {
    constexpr u32 page = 4096;
    for (const u32 index_shift : {0U, 1U, 2U}) {
        for (u32 size = 0; size < 40; ++size) {
            for (u32 count = 0; count < 24; ++count) {
                // At the start of a host buffer, inside a word, and up to the end of the buffer
                for (const u32 offset : {0U, 1U, 2U, 3U, 4U, page - size}) {
                    CAPTURE(index_shift, size, count, offset);
                    const auto input = MakeQuadIndexInput(offset, size, count, index_shift);
                    REQUIRE(input.num_indices == (std::min)(count, size >> index_shift));
                    const u32 bytes = input.num_indices << index_shift;
                    if (bytes == 0) {
                        REQUIRE(input.range == 0);
                        continue;
                    }
                    REQUIRE(input.range >= bytes);
                    REQUIRE(input.range < bytes + 4);
                    REQUIRE(offset + input.range <= page);
                    if (offset % 4 == 0) {
                        // The shader counts whole words from the offset: they hold every index
                        REQUIRE(input.range / 4 * 4 >= bytes);
                    }
                }
            }
        }
    }
    // A count whose bytes don't fit in 32 bits
    const auto large = MakeQuadIndexInput(16, 64, 0xFFFFFFFF, 2);
    CHECK(large.num_indices == 16);
    CHECK(large.range == 64);
}

TEST_CASE("8-bit index pass gives zero for the indices past the index buffer",
          "[index_pass_input]") {
    // The pass is called directly: a device with 8-bit indices of its own never uses it.
    Passes passes;
    if (!passes.device.SupportsUint8Indices()) {
        SKIP("No 8-bit and 16-bit storage");
    }
    Vulkan::Uint8Pass pass(passes.device, passes.scheduler, passes.descriptor_pool,
                           passes.staging_pool, passes.queue);
    const auto check = [&](u32 size, u32 count, VkBuffer source) {
        CAPTURE(size, count);
        passes.WriteInput(0, size, 0);
        const VkBuffer staging = passes.FillStaging(count * sizeof(u16));
        const auto result = pass.Assemble(count, source, 0, size);
        REQUIRE(result.first != VK_NULL_HANDLE);
        // With nothing to bind the pass doesn't run, and the indices are somewhere else
        CHECK((result.first == staging) == (size != 0));
        std::vector<u16> expected(count);
        for (u32 position = 0; position < (std::min)(size, count); ++position) {
            const u32 value = IndexValue(position);
            expected[position] = static_cast<u16>(value == 0xFF ? 0xFFFF : value);
        }
        CHECK(passes.Read<u16>(result, count) == expected);
    };
    const VkBuffer bound = *passes.input;
    check(60, 60, bound);
    check(80, 60, bound);
    // The draw goes past the index buffer, by less than a word, and by more than a workgroup
    check(59, 60, bound);
    check(1, 60, bound);
    check(100, 3000, bound);
    // An empty index buffer: nothing may be read of what comes with it, even no buffer at all
    check(0, 60, bound);
    check(0, 60, VK_NULL_HANDLE);
    CHECK(pass.Assemble(0, bound, 0, 60).first == VK_NULL_HANDLE);
    CHECK(pass.Assemble(0, bound, 0, 0).first == VK_NULL_HANDLE);
}

TEST_CASE("Quad index pass gives zero for the indices past the index buffer",
          "[index_pass_input]") {
    constexpr std::array formats{IndexFormat::UnsignedByte, IndexFormat::UnsignedShort,
                                 IndexFormat::UnsignedInt};
    constexpr u32 base_vertex = 1000;
    Passes passes;
    Vulkan::QuadIndexedPass pass(passes.device, passes.scheduler, passes.descriptor_pool,
                                 passes.staging_pool, passes.queue);
    const auto check = [&](u32 index_shift, bool is_strip, u32 size, u32 count, VkBuffer source) {
        CAPTURE(index_shift, is_strip, size, count);
        passes.WriteInput(0, size, index_shift);
        std::vector<u32> expected;
        for (u32 quad = 0; quad < QuadCount(count, is_strip); ++quad) {
            constexpr std::array<u32, 6> list{0, 1, 2, 0, 2, 3};
            constexpr std::array<u32, 6> strip{0, 3, 1, 0, 2, 3};
            for (const u32 vertex : is_strip ? strip : list) {
                const u32 position = quad * (is_strip ? 2 : 4) + vertex;
                const u32 value = position < size >> index_shift ? IndexValue(position) : 0;
                expected.push_back(value + base_vertex);
            }
        }
        const VkBuffer staging = passes.FillStaging(expected.size() * sizeof(u32));
        const auto result =
            pass.Assemble(formats[index_shift], count, base_vertex, source, 0, size, is_strip);
        REQUIRE(result.first != VK_NULL_HANDLE);
        // With nothing to bind the pass doesn't run, and the indices are somewhere else
        CHECK((result.first == staging) == (size >> index_shift != 0));
        CHECK(passes.Read<u32>(result, expected.size()) == expected);
    };
    const VkBuffer bound = *passes.input;
    for (const u32 index_shift : {0U, 1U, 2U}) {
        for (const bool is_strip : {false, true}) {
            // The draw ends with the index buffer, in the middle of a word too, or before it
            check(index_shift, is_strip, 12U << index_shift, 12, bound);
            check(index_shift, is_strip, 14U << index_shift, 14, bound);
            check(index_shift, is_strip, 40U << index_shift, 12, bound);
            // It goes past the index buffer, which ends inside a word or an index
            check(index_shift, is_strip, 5U << index_shift, 12, bound);
            check(index_shift, is_strip, (5U << index_shift) + 1, 12, bound);
            check(index_shift, is_strip, 1U << index_shift, 12, bound);
            // An empty index buffer, or one without a whole index
            check(index_shift, is_strip, 0, 12, bound);
            check(index_shift, is_strip, 0, 12, VK_NULL_HANDLE);
            if (index_shift != 0) {
                check(index_shift, is_strip, 1, 12, bound);
            }
        }
    }
    CHECK(pass.Assemble(formats[2], 3, 0, bound, 0, 64, false).first == VK_NULL_HANDLE);
}
