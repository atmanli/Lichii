// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <type_traits>

#include "tests/video_core/fake_ngx.h"

#define NGX_EXPORT extern "C" [[gnu::visibility("default")]]

namespace Vulkan::Ngx {
struct Feature {};
} // namespace Vulkan::Ngx

namespace {

using namespace Vulkan::Ngx;

constexpr Result SUCCESS = 1;
constexpr Result INVALID_PARAMETER = 0xBAD00005;

Tests::FakeNgx fake;
PFN_vkCmdClearColorImage clear_color_image{};
PFN_vkCmdPipelineBarrier pipeline_barrier{};

class FakeParameters final : public Parameters {
public:
    void Set(const char* name, unsigned long long value) override {
        values[name] = value;
    }
    void Set(const char* name, float value) override {
        values[name] = value;
    }
    void Set(const char* name, double value) override {
        values[name] = value;
    }
    void Set(const char* name, unsigned int value) override {
        values[name] = value;
    }
    void Set(const char* name, int value) override {
        values[name] = value;
    }
    void Set(const char*, D3d11Resource*) override {}
    void Set(const char*, D3d12Resource*) override {}
    void Set(const char* name, void* value) override {
        values[name] = value;
    }

    Result Get(const char* name, unsigned long long* value) const override {
        return Read(name, value);
    }
    Result Get(const char* name, float* value) const override {
        return Read(name, value);
    }
    Result Get(const char* name, double* value) const override {
        return Read(name, value);
    }
    Result Get(const char* name, unsigned int* value) const override {
        return Read(name, value);
    }
    Result Get(const char* name, int* value) const override {
        return Read(name, value);
    }
    Result Get(const char*, D3d11Resource**) const override {
        return INVALID_PARAMETER;
    }
    Result Get(const char*, D3d12Resource**) const override {
        return INVALID_PARAMETER;
    }
    Result Get(const char* name, void** value) const override {
        return Read(name, value);
    }

    void Reset() override {
        values.clear();
    }

    Tests::NgxValues values;

private:
    template <typename T>
    Result Read(const char* name, T* value) const {
        const auto it = values.find(name);
        if (it == values.end()) {
            return INVALID_PARAMETER;
        }
        return std::visit(
            [value](auto stored) {
                if constexpr (std::is_convertible_v<decltype(stored), T>) {
                    *value = static_cast<T>(stored);
                    return SUCCESS;
                } else {
                    return INVALID_PARAMETER;
                }
            },
            it->second);
    }
};

Result GetOptimalSettings(Parameters* parameters) {
    u32 width{};
    u32 height{};
    int quality{};
    parameters->Get("Width", &width);
    parameters->Get("Height", &height);
    parameters->Get("PerfQualityValue", &quality);
    // Performance, Balanced, Quality, Ultra Performance, Ultra Quality (which no model has), DLAA
    constexpr float RATIOS[]{0.5f, 0.58f, 2.0f / 3.0f, 1.0f / 3.0f, 0.0f, 1.0f};
    const float ratio = RATIOS[quality];
    const auto scaled = [ratio](u32 size) {
        return static_cast<u32>(static_cast<float>(size) * ratio + 0.5f);
    };
    parameters->Set("OutWidth", scaled(width));
    parameters->Set("OutHeight", scaled(height));
    const bool dynamic = quality < 3;
    parameters->Set("DLSS.Get.Dynamic.Min.Render.Width", dynamic ? width / 2 : scaled(width));
    parameters->Set("DLSS.Get.Dynamic.Min.Render.Height", dynamic ? height / 2 : scaled(height));
    parameters->Set("DLSS.Get.Dynamic.Max.Render.Width", dynamic ? width : scaled(width));
    parameters->Set("DLSS.Get.Dynamic.Max.Render.Height", dynamic ? height : scaled(height));
    return SUCCESS;
}

Result GetStats(Parameters* parameters) {
    parameters->Set("SizeInBytes", 200'000'000ULL);
    return SUCCESS;
}

ImageResource Image(const FakeParameters& parameters, const char* name) {
    void* image{};
    parameters.Get(name, &image);
    return image ? *static_cast<const ImageResource*>(image) : ImageResource{};
}

/// Fills the output, which looks like a compute shader's write from outside, as DLSS's is.
void FillOutput(VkCommandBuffer cmdbuf, const ImageResource& output) {
    const auto barrier = [cmdbuf](VkPipelineStageFlags src_stage, VkAccessFlags src_access,
                                  VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
        const VkMemoryBarrier memory{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = src_access,
            .dstAccessMask = dst_access,
        };
        pipeline_barrier(cmdbuf, src_stage, dst_stage, 0, 1, &memory, 0, nullptr, 0, nullptr);
    };
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    clear_color_image(cmdbuf, output.image, VK_IMAGE_LAYOUT_GENERAL, &Tests::FAKE_NGX_COLOR, 1,
                      &output.range);
    barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
}

} // Anonymous namespace

NGX_EXPORT Tests::FakeNgx* GetFakeNgx() {
    return &fake;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_RequiredExtensions(u32* instance_count,
                                                      const char*** instance_names,
                                                      u32* device_count,
                                                      const char*** device_names) {
    ++fake.questions;
    *instance_count = 0;
    *instance_names = nullptr;
    *device_count = static_cast<u32>(fake.device_extensions.size());
    *device_names = fake.device_extensions.data();
    return SUCCESS;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_Init_ProjectID_Ext(const char*, s32, const char*,
                                                      const wchar_t* data_path, VkInstance,
                                                      VkPhysicalDevice, VkDevice device,
                                                      PFN_vkGetInstanceProcAddr,
                                                      PFN_vkGetDeviceProcAddr get_device_proc_addr,
                                                      u32, const FeatureInfo* info) {
    ++fake.starts;
    fake.data_path = data_path;
    fake.paths.assign(info->paths, info->paths + info->path_count);
    clear_color_image = reinterpret_cast<PFN_vkCmdClearColorImage>(
        get_device_proc_addr(device, "vkCmdClearColorImage"));
    pipeline_barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(
        get_device_proc_addr(device, "vkCmdPipelineBarrier"));
    return fake.init_result;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_Shutdown1(VkDevice, s32* in_use) {
    ++fake.shutdowns;
    *in_use = 0;
    return SUCCESS;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_AllocateParameters(Parameters** parameters) {
    ++fake.parameters;
    *parameters = new FakeParameters;
    return SUCCESS;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_GetCapabilityParameters(Parameters** parameters) {
    NVSDK_NGX_VULKAN_AllocateParameters(parameters);
    (*parameters)->Set("SuperSampling.Available", fake.available);
    (*parameters)->Set("DLSSOptimalSettingsCallback", reinterpret_cast<void*>(&GetOptimalSettings));
    (*parameters)->Set("DLSSGetStatsCallback", reinterpret_cast<void*>(&GetStats));
    return SUCCESS;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_DestroyParameters(Parameters* parameters) {
    --fake.parameters;
    delete static_cast<FakeParameters*>(parameters);
    return SUCCESS;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_CreateFeature1(VkDevice, VkCommandBuffer, u32 feature,
                                                  Parameters* parameters, Feature** handle) {
    if (feature != SUPER_SAMPLING) {
        return INVALID_PARAMETER;
    }
    fake.created.push_back(static_cast<const FakeParameters*>(parameters)->values);
    if (!Succeeded(fake.create_result)) {
        return fake.create_result;
    }
    ++fake.features;
    *handle = new Feature;
    return SUCCESS;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_ReleaseFeature(Feature* handle) {
    if (fake.releasing) {
        fake.releasing();
    }
    --fake.features;
    delete handle;
    return SUCCESS;
}

NGX_EXPORT Result NVSDK_NGX_VULKAN_EvaluateFeature(VkCommandBuffer cmdbuf, const Feature*,
                                                   Parameters* parameters, void*) {
    const auto& given = *static_cast<const FakeParameters*>(parameters);
    const auto& evaluation = fake.evaluations.emplace_back(Tests::FakeNgx::Evaluation{
        .values = given.values,
        .color = Image(given, "Color"),
        .depth = Image(given, "Depth"),
        .motion = Image(given, "MotionVectors"),
        .output = Image(given, "Output"),
    });
    if (!Succeeded(fake.evaluate_result)) {
        return fake.evaluate_result;
    }
    FillOutput(cmdbuf, evaluation.output);
    return SUCCESS;
}
