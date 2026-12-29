// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <type_traits>

#include <dlfcn.h>

#include "common/logging.h"
#include "video_core/vulkan_common/ngx.h"

namespace Vulkan::Ngx {

std::optional<Api> Load(const char* library) {
    void* const module = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!module) {
        LOG_WARNING(Render_Vulkan, "NVIDIA DLSS: can't load {} of NVIDIA's driver ({})", library,
                    dlerror());
        return std::nullopt;
    }
    Api api;
    const auto find = [&](auto& function, const char* name) {
        function =
            reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(module, name));
        if (!function) {
            LOG_WARNING(Render_Vulkan, "NVIDIA DLSS: {} has no {}", library, name);
        }
        return function != nullptr;
    };
    if (find(api.required_extensions, "NVSDK_NGX_VULKAN_RequiredExtensions") &&
        find(api.init, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext") &&
        find(api.shutdown, "NVSDK_NGX_VULKAN_Shutdown1") &&
        find(api.get_capability_parameters, "NVSDK_NGX_VULKAN_GetCapabilityParameters") &&
        find(api.allocate_parameters, "NVSDK_NGX_VULKAN_AllocateParameters") &&
        find(api.destroy_parameters, "NVSDK_NGX_VULKAN_DestroyParameters") &&
        find(api.create_feature, "NVSDK_NGX_VULKAN_CreateFeature1") &&
        find(api.release_feature, "NVSDK_NGX_VULKAN_ReleaseFeature") &&
        find(api.evaluate_feature, "NVSDK_NGX_VULKAN_EvaluateFeature")) {
        return api;
    }
    dlclose(module);
    return std::nullopt;
}

} // namespace Vulkan::Ngx
