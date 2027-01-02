// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan_core.h>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <vector>

namespace Vulkan::vk {
struct DeviceDispatch;
}

namespace ff4 {
enum class PyramidMode { automatic, original, tiled };
struct Device {
    VkPhysicalDevice physical;
    VkDevice device;
    const Vulkan::vk::DeviceDispatch* dispatch;
    // Optional. Automatic mode may submit a private, synchronous startup probe.
    // The caller must hold exclusive queue access during construction.
    VkQueue probeQueue = VK_NULL_HANDLE;
    uint32_t probeFamily = 0;
    PyramidMode pyramidMode = PyramidMode::automatic;
    // Requires Vulkan 1.2+ and shaderFloat16 enabled on the logical device.
    bool mixedWeightDots = false;
    // Requires FF4_BUILD_AUX_SHADERS, as does forced tiled mode.
    bool edgeGuard = false;
    // Allocate independent flow scratch images and batch independent dispatches.
    bool pairedFlow = false;
    // Extend mixedWeightDots to feature extraction. Requires mixedWeightDots.
    bool mixedFeatures = false;
};
struct Config {
    VkExtent2D extent;
    float flowScale = 1.0f;
    uint32_t multiplier = 2;
};
struct Images {
    // Borrowed RGBA8 UNORM images, one mip, one layer, GENERAL during dispatch.
    VkImage input;
    VkImage alternate = VK_NULL_HANDLE;
    // One or two banks, each containing multiplier - 1 outputs in time order.
    std::vector<VkImage> outputs;
};
// midpoint writes only t=1/2 into the first slot of the selected output bank.
// interpolate always uses the configured multiplier, including after a midpoint.
enum class Step { seed, advance, interpolate, midpoint };

// Optional caller-owned VK_QUERY_TYPE_TIMESTAMP pool. Reset four consecutive
// queries before recording. The queue family must support timestamp queries.
// Interpolation writes start, prepared, flow complete and synthesis complete.
// Seed and advance only write start and prepared. Read after submission completes.
struct Timestamps {
    VkQueryPool pool = VK_NULL_HANDLE;
    uint32_t first = 0;
};

// Enable all three on Vulkan 1.1 only. Vulkan 1.2 promotes them to core.
inline constexpr const char* extensions11[] = {
    VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME,
    VK_KHR_SPIRV_1_4_EXTENSION_NAME,
    VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME,
};
// Capability check for device selection. Enable the documented features at device creation.
bool supports(const Device& gpu);
bool supportsMixedPrecision(const Device& gpu);
// Maximum size of a user-supplied PE file. Check before allocating a read buffer.
inline constexpr std::size_t maxFileBytes = 64 * 1024 * 1024;
// CPU-only check of the 32 LSFG 4.0 programs. Does not authenticate unrelated DLL code.
bool accepts(const std::vector<uint8_t>& file);
class Session {
  public:
    Session(Device device, Config config, const Images& images, const std::vector<uint8_t>& file);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Record into an open primary command buffer. Caller serializes submissions.
    // Start at bank 0 with seed. Toggle bank at each successive input.
    // Returns the index of the first output in Images::outputs and the number written.
    struct Range {
        uint32_t first, count;
    };
    Range record(VkCommandBuffer cmd, uint32_t bank, Step step, bool alternate = false,
                 Timestamps timestamps = {}) const;
    // Compute barriers before synthesis for a complete interpolation, excluding reset.
    std::size_t barrierCount() const;
    VkDeviceSize allocatedBytes() const;
    bool usesTiledPyramid() const;

  private:
    struct State;
    std::unique_ptr<State> state;
};
} // namespace ff4
