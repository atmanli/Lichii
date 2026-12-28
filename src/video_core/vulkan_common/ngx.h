// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The part of NVIDIA NGX that DLSS super resolution needs, as libnvidia-ngx.so.1 of NVIDIA's Linux
// driver exports it. These declarations are Lichii's own and need none of NVIDIA's NGX headers. The
// layouts and the driver's argument orders are documented by RetroArch's gfx/nvidia/ngx_loader.h
// (MIT), and the parameters by NVIDIA's Streamline source (MIT), which uses NGX on Windows.

#pragma once

#include <optional>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan::Ngx {

inline constexpr const char* LIBRARY = "libnvidia-ngx.so.1";
inline constexpr u32 SDK_VERSION = 0x15;
inline constexpr s32 CUSTOM_ENGINE = 0;
inline constexpr u32 SUPER_SAMPLING = 1; ///< The feature that is DLSS super resolution

using Result = u32;

[[nodiscard]] constexpr bool Succeeded(Result result) {
    return (result & 0xFFF00000) != 0xBAD00000;
}

/// DLSS.Feature.Create.Flags
enum CreateFlags : s32 {
    HDR_COLOR = 1 << 0,
    MOTION_AT_RENDER_SIZE = 1 << 1,
    MOTION_JITTERED = 1 << 2,
    DEPTH_INVERTED = 1 << 3,
    AUTO_EXPOSURE = 1 << 6,
};

struct D3d11Resource;
struct D3d12Resource;

/// NGX's named values. NGX makes the objects and is called through their virtual functions, so the
/// order and types below are its interface, the unused ones included.
class Parameters {
public:
    virtual void Set(const char* name, unsigned long long value) = 0;
    virtual void Set(const char* name, float value) = 0;
    virtual void Set(const char* name, double value) = 0;
    virtual void Set(const char* name, unsigned int value) = 0;
    virtual void Set(const char* name, int value) = 0;
    virtual void Set(const char* name, D3d11Resource* value) = 0;
    virtual void Set(const char* name, D3d12Resource* value) = 0;
    virtual void Set(const char* name, void* value) = 0;

    virtual Result Get(const char* name, unsigned long long* value) const = 0;
    virtual Result Get(const char* name, float* value) const = 0;
    virtual Result Get(const char* name, double* value) const = 0;
    virtual Result Get(const char* name, unsigned int* value) const = 0;
    virtual Result Get(const char* name, int* value) const = 0;
    virtual Result Get(const char* name, D3d11Resource** value) const = 0;
    virtual Result Get(const char* name, D3d12Resource** value) const = 0;
    virtual Result Get(const char* name, void** value) const = 0;

    virtual void Reset() = 0;

protected:
    ~Parameters() = default;
};

/// Where NGX looks for features and sends its log. NGX keeps reading it until it is shut down.
struct FeatureInfo {
    const wchar_t* const* paths{};
    u32 path_count{};
    void* internal{};
    void (*log)(const char* message, s32 level, s32 feature){};
    s32 log_level{}; ///< 0 is off, 1 on and 2 verbose
    bool log_only_to_callback{};
};
static_assert(sizeof(FeatureInfo) == 40);

/// An image as the Color, Depth, MotionVectors and Output parameters point to it.
struct ImageResource {
    VkImageView view{};
    VkImage image{};
    VkImageSubresourceRange range{};
    VkFormat format{};
    u32 width{};
    u32 height{};
    s32 type{}; ///< 0 is an image view
    bool writable{};
};
static_assert(sizeof(ImageResource) == 56);

struct Feature;

struct Api {
    Result (*required_extensions)(u32* instance_count, const char*** instance_names,
                                  u32* device_count, const char*** device_names){};
    Result (*init)(const char* project_id, s32 engine_type, const char* engine_version,
                   const wchar_t* data_path, VkInstance instance, VkPhysicalDevice physical,
                   VkDevice device, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                   PFN_vkGetDeviceProcAddr get_device_proc_addr, u32 sdk_version,
                   const FeatureInfo* info){};
    Result (*shutdown)(VkDevice device, s32* in_use){};
    Result (*get_capability_parameters)(Parameters** parameters){};
    Result (*allocate_parameters)(Parameters** parameters){};
    Result (*destroy_parameters)(Parameters* parameters){};
    Result (*create_feature)(VkDevice device, VkCommandBuffer cmdbuf, u32 feature,
                             Parameters* parameters, Feature** handle){};
    Result (*release_feature)(Feature* handle){};
    Result (*evaluate_feature)(VkCommandBuffer cmdbuf, const Feature* handle,
                               Parameters* parameters, void* progress_callback){};
};

/// The functions of the driver's NGX library, which then stays loaded. Nothing when the library or
/// one of them is missing; the log says which.
[[nodiscard]] std::optional<Api> Load(const char* library = LIBRARY);

} // namespace Vulkan::Ngx
