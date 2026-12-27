// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <latch>
#include <new>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/fast_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_pipeline_library.h"
#include "video_core/vulkan_common/graphics_pipeline_library_policy.h"

TEST_CASE("Fast-linked graphics pipeline libraries require supported drivers and features",
          "[video_core][gpl]") {
    using Vulkan::CanUseFastLinkedGraphicsPipelineLibrary;

    CHECK(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                  VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                  VK_DRIVER_ID_MESA_RADV));
    CHECK(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                  VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                        VK_DRIVER_ID_AMD_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(false, true, true, true, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, false, true, true, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, false, true, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, false, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, false,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
}

TEST_CASE("GraphicsPipelineLibraryCache deduplicates concurrent builds and caches failures",
          "[video_core][gpl]") {
    Vulkan::GraphicsPipelineLibraryCache cache;
    std::atomic<int> calls{};
    std::latch entered{1};
    std::latch release{1};

    std::shared_ptr<const Vulkan::GplLibrary> first;
    std::shared_ptr<const Vulkan::GplLibrary> second;
    std::jthread t1([&] {
        first = cache.GetOrCreate(
            Vulkan::GplPart::Fragment, "missing-pipeline",
            [&] {
                calls.fetch_add(1, std::memory_order_relaxed);
                entered.count_down();
                release.wait();
                return Vulkan::GplLibrary{};
            },
            0x1234ULL);
    });
    entered.wait();
    std::jthread t2([&] {
        second = cache.GetOrCreate(
            Vulkan::GplPart::Fragment, "missing-pipeline",
            [&] {
                calls.fetch_add(1, std::memory_order_relaxed);
                return Vulkan::GplLibrary{};
            },
            0x1234ULL);
    });
    release.count_down();
    t1.join();
    t2.join();

    // Builder ran once, failed null library is cached and not retried, and PruneUnused keeps failed
    // entries so they are not retried.
    CHECK(calls.load() == 1);
    CHECK(first == nullptr);
    CHECK(second == nullptr);
    CHECK(cache.PruneUnused() == 0);
}

TEST_CASE("GraphicsPipelineLibraryCache caches vertex-input and fragment-output failures",
          "[video_core][gpl]") {
    Vulkan::GraphicsPipelineLibraryCache cache;
    std::atomic<int> vi_calls{};
    std::atomic<int> fo_calls{};

    CHECK(cache.GetOrCreate(
              Vulkan::GplPart::VertexInput, "vi-key",
              [&] {
                  vi_calls.fetch_add(1, std::memory_order_relaxed);
                  return Vulkan::GplLibrary{};
              },
              0ULL) == nullptr);
    CHECK(cache.GetOrCreate(
              Vulkan::GplPart::VertexInput, "vi-key",
              [&] {
                  vi_calls.fetch_add(1, std::memory_order_relaxed);
                  return Vulkan::GplLibrary{};
              },
              0ULL) == nullptr);

    CHECK(cache.GetOrCreate(
              Vulkan::GplPart::FragmentOutput, "fo-key",
              [&] {
                  fo_calls.fetch_add(1, std::memory_order_relaxed);
                  return Vulkan::GplLibrary{};
              },
              0ULL) == nullptr);
    CHECK(cache.GetOrCreate(
              Vulkan::GplPart::FragmentOutput, "fo-key",
              [&] {
                  fo_calls.fetch_add(1, std::memory_order_relaxed);
                  return Vulkan::GplLibrary{};
              },
              0ULL) == nullptr);

    CHECK(vi_calls.load() == 1);
    CHECK(fo_calls.load() == 1);
}

TEST_CASE("MakeVertexInputLibraryKey normalizes dynamic state and distinguishes static state",
          "[video_core][gpl]") {
    const std::array<VkDynamicState, 2> dyn_stride_restart{
        VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT,
        VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT,
    };
    const VkPipelineDynamicStateCreateInfo dynamic_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = static_cast<u32>(dyn_stride_restart.size()),
        .pDynamicStates = dyn_stride_restart.data(),
    };
    VkVertexInputBindingDescription binding_a{0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputBindingDescription binding_b{0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attr_a{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
    VkVertexInputAttributeDescription attr_b{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
    VkVertexInputBindingDivisorDescriptionEXT divisor_a{0, 1};
    VkVertexInputBindingDivisorDescriptionEXT divisor_b{0, 2};
    VkPipelineVertexInputDivisorStateCreateInfoEXT div_ci_a{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
        .vertexBindingDivisorCount = 1,
        .pVertexBindingDivisors = &divisor_a,
    };
    VkPipelineVertexInputDivisorStateCreateInfoEXT div_ci_b = div_ci_a;
    div_ci_b.pVertexBindingDivisors = &divisor_b;

    VkPipelineVertexInputStateCreateInfo vi{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &binding_a,
        .vertexAttributeDescriptionCount = 1,
        .pVertexAttributeDescriptions = &attr_a,
    };
    VkGraphicsPipelineCreateInfo whole{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pVertexInputState = &vi,
        .pDynamicState = &dynamic_ci,
    };
    VkPipelineInputAssemblyStateCreateInfo ia{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE,
    };

    const auto key_base = Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia);

    // Dynamic stride is ignored when VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT is set.
    vi.pVertexBindingDescriptions = &binding_b;
    CHECK(Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia) == key_base);
    vi.pVertexBindingDescriptions = &binding_a;

    // Static topology, attribute format, and divisor are distinguished.
    ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    CHECK(Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia) != key_base);
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    vi.pVertexAttributeDescriptions = &attr_b;
    CHECK(Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia) != key_base);
    vi.pVertexAttributeDescriptions = &attr_a;

    vi.pNext = &div_ci_a;
    const auto key_div_a = Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia);
    vi.pNext = &div_ci_b;
    const auto key_div_b = Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia);
    CHECK(key_div_a != key_base);
    CHECK(key_div_a != key_div_b);

    // When VK_DYNAMIC_STATE_VERTEX_INPUT_EXT is dynamic, static vertex input state is ignored.
    const std::array<VkDynamicState, 1> dyn_vi{VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    const VkPipelineDynamicStateCreateInfo dyn_vi_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = static_cast<u32>(dyn_vi.size()),
        .pDynamicStates = dyn_vi.data(),
    };
    whole.pDynamicState = &dyn_vi_ci;
    vi.pVertexAttributeDescriptions = &attr_a;
    vi.pNext = nullptr;
    const auto key_dyn_vi_a = Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia);
    vi.pVertexAttributeDescriptions = &attr_b;
    vi.pNext = &div_ci_b;
    CHECK(Vulkan::Detail::MakeVertexInputLibraryKey(whole, ia) == key_dyn_vi_a);
}

TEST_CASE("MakeFragmentOutputLibraryKey distinguishes render pass, MSAA, and blend attachments",
          "[video_core][gpl]") {
    VkPipelineMultisampleStateCreateInfo ms{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState att_a{
        .blendEnable = VK_FALSE,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendAttachmentState att_b = att_a;
    att_b.blendEnable = VK_TRUE;
    VkPipelineColorBlendStateCreateInfo cb{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att_a,
    };
    VkGraphicsPipelineCreateInfo whole{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .renderPass = reinterpret_cast<VkRenderPass>(uintptr_t{1}),
        .subpass = 0,
    };

    const auto key_base = Vulkan::Detail::MakeFragmentOutputLibraryKey(whole, ms, &cb);

    whole.renderPass = reinterpret_cast<VkRenderPass>(uintptr_t{2});
    CHECK(Vulkan::Detail::MakeFragmentOutputLibraryKey(whole, ms, &cb) != key_base);
    whole.renderPass = reinterpret_cast<VkRenderPass>(uintptr_t{1});

    ms.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
    CHECK(Vulkan::Detail::MakeFragmentOutputLibraryKey(whole, ms, &cb) != key_base);
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    cb.pAttachments = &att_b;
    CHECK(Vulkan::Detail::MakeFragmentOutputLibraryKey(whole, ms, &cb) != key_base);
}

TEST_CASE("GraphicsPipelineLibraryCache propagates VK_ERROR_DEVICE_LOST to owner and waiters",
          "[video_core][gpl]") {
    Vulkan::GraphicsPipelineLibraryCache cache;
    std::latch entered{1};
    std::latch release{1};
    std::atomic<bool> owner_device_lost{};
    std::atomic<bool> waiter_device_lost{};

    std::jthread t1([&] {
        try {
            (void)cache.GetOrCreate(
                Vulkan::GplPart::VertexInput, "device-lost-key",
                [&]() -> Vulkan::GplLibrary {
                    entered.count_down();
                    release.wait();
                    throw Vulkan::vk::Exception{VK_ERROR_DEVICE_LOST};
                },
                0ULL);
        } catch (const Vulkan::vk::Exception& ex) {
            owner_device_lost.store(ex.GetResult() == VK_ERROR_DEVICE_LOST);
        }
    });
    entered.wait();
    std::jthread t2([&] {
        try {
            (void)cache.GetOrCreate(
                Vulkan::GplPart::VertexInput, "device-lost-key",
                []() -> Vulkan::GplLibrary { return {}; }, 0ULL);
        } catch (const Vulkan::vk::Exception& ex) {
            waiter_device_lost.store(ex.GetResult() == VK_ERROR_DEVICE_LOST);
        }
    });
    while (cache.WaitCount(Vulkan::GplPart::VertexInput) == 0) {
        std::this_thread::yield();
    }
    release.count_down();
    t1.join();
    t2.join();

    CHECK(owner_device_lost.load());
    CHECK(waiter_device_lost.load());

    // Subsequent calls on the same key must still propagate device loss without rebuilding.
    bool subsequent_device_lost = false;
    bool rebuilt = false;
    try {
        (void)cache.GetOrCreate(
            Vulkan::GplPart::VertexInput, "device-lost-key",
            [&]() -> Vulkan::GplLibrary {
                rebuilt = true;
                return {};
            },
            0ULL);
    } catch (const Vulkan::vk::Exception& ex) {
        subsequent_device_lost = ex.GetResult() == VK_ERROR_DEVICE_LOST;
    }
    CHECK(subsequent_device_lost);
    CHECK_FALSE(rebuilt);
}

namespace {
void VKAPI_CALL NoOpDestroyPipeline(VkDevice, VkPipeline, const VkAllocationCallbacks*) {}

Vulkan::GplLibrary MakeDummyLibrary() {
    static const Vulkan::vk::DeviceDispatch dispatch{
        .vkDestroyPipeline = &NoOpDestroyPipeline,
    };
    return Vulkan::GplLibrary{
        .pipeline = Vulkan::vk::Pipeline{reinterpret_cast<VkPipeline>(uintptr_t{1}),
                                         reinterpret_cast<VkDevice>(uintptr_t{1}), dispatch},
    };
}
} // Anonymous namespace

TEST_CASE("GraphicsPipelineLibraryCache retries transient allocation failures on next request",
          "[video_core][gpl]") {
    const auto check_retry = [](const char* key, auto throw_oom) {
        Vulkan::GraphicsPipelineLibraryCache cache;
        std::atomic<int> calls{};
        std::latch entered{1};
        std::latch release{1};

        std::shared_ptr<const Vulkan::GplLibrary> first;
        std::shared_ptr<const Vulkan::GplLibrary> waiter;
        std::atomic<bool> owner_threw{};
        std::atomic<bool> waiter_threw{};

        std::jthread t1([&] {
            try {
                first = cache.GetOrCreate(
                    Vulkan::GplPart::VertexInput, key,
                    [&]() -> Vulkan::GplLibrary {
                        calls.fetch_add(1, std::memory_order_relaxed);
                        entered.count_down();
                        release.wait();
                        throw_oom();
                        return {};
                    },
                    0ULL);
            } catch (...) {
                owner_threw.store(true);
            }
        });
        entered.wait();
        std::jthread t2([&] {
            try {
                waiter = cache.GetOrCreate(
                    Vulkan::GplPart::VertexInput, key,
                    [&]() -> Vulkan::GplLibrary {
                        calls.fetch_add(1, std::memory_order_relaxed);
                        return MakeDummyLibrary();
                    },
                    0ULL);
            } catch (...) {
                waiter_threw.store(true);
            }
        });
        while (cache.WaitCount(Vulkan::GplPart::VertexInput) == 0) {
            std::this_thread::yield();
        }
        release.count_down();
        t1.join();
        t2.join();

        CHECK_FALSE(owner_threw.load());
        CHECK_FALSE(waiter_threw.load());
        CHECK(calls.load() == 1);
        CHECK(first == nullptr);
        CHECK(waiter == nullptr);

        // Next request retries the same key and succeeds.
        const auto second = cache.GetOrCreate(
            Vulkan::GplPart::VertexInput, key,
            [&]() -> Vulkan::GplLibrary {
                calls.fetch_add(1, std::memory_order_relaxed);
                return MakeDummyLibrary();
            },
            0ULL);
        CHECK(calls.load() == 2);
        REQUIRE(second != nullptr);

        // Subsequent request hits the cached library.
        const auto third = cache.GetOrCreate(
            Vulkan::GplPart::VertexInput, key,
            [&]() -> Vulkan::GplLibrary {
                calls.fetch_add(1, std::memory_order_relaxed);
                return MakeDummyLibrary();
            },
            0ULL);
        CHECK(calls.load() == 2);
        CHECK(third == second);
    };

    SECTION("VK_ERROR_OUT_OF_DEVICE_MEMORY") {
        check_retry("oom-device-key",
                    [] { throw Vulkan::vk::Exception{VK_ERROR_OUT_OF_DEVICE_MEMORY}; });
    }
    SECTION("VK_ERROR_OUT_OF_HOST_MEMORY") {
        check_retry("oom-host-key",
                    [] { throw Vulkan::vk::Exception{VK_ERROR_OUT_OF_HOST_MEMORY}; });
    }
    SECTION("std::bad_alloc") {
        check_retry("oom-bad-alloc-key", [] { throw std::bad_alloc{}; });
    }
}
