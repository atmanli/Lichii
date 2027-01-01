// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// NVIDIA DLSS on Linux, where NVIDIA has no Streamline. This takes its place under the renderer:
// streamline.h, and the Streamline calls StreamlineDlssUpscaler makes, on the NGX library of
// NVIDIA's driver. NGX is given what Streamline's DLSS plugin gives it on Windows
// (source/plugins/sl.dlss/dlssEntry.cpp in NVIDIA-RTX/Streamline, MIT).

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <vulkan/utility/vk_format_utils.h>

#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "video_core/vulkan_common/ngx.h"
#include "video_core/vulkan_common/streamline.h"
#include "video_core/vulkan_common/streamline_api.h"

namespace Vulkan::Streamline {
namespace {

// The same as on Windows (streamline.cpp): the driver may key behaviour off it.
constexpr const char* PROJECT_ID = "8d3e2f9a-6b41-4c7e-9a52-1f0c3b7d5e64";
// NVIDIA's name for the DLSS file, up to its version. NGX looks for it.
constexpr std::string_view MODEL_PREFIX = "libnvidia-ngx-dlss.so.";

constexpr std::array PRESET_HINTS{
    "DLSS.Hint.Render.Preset.DLAA",
    "DLSS.Hint.Render.Preset.Quality",
    "DLSS.Hint.Render.Preset.Balanced",
    "DLSS.Hint.Render.Preset.Performance",
    "DLSS.Hint.Render.Preset.UltraPerformance",
};

/// What a feature is made for: a change of any of it takes a new feature.
struct FeatureSettings {
    u32 output_width{};
    u32 output_height{};
    s32 quality{};
    s32 flags{};
    std::array<u32, PRESET_HINTS.size()> presets{};

    bool operator==(const FeatureSettings&) const = default;
};

struct Viewport {
    sl::DLSSOptions options{};
    sl::Constants constants{};
    Ngx::Feature* feature{};
    FeatureSettings feature_settings{};
};

struct State {
    std::optional<Ngx::Api> ngx;
    std::vector<std::string> instance_extensions;
    std::vector<std::string> device_extensions;
    bool started{};
    VkDevice device{}; ///< Set while NGX runs on it
    // NGX reads these until it is shut down.
    std::wstring folder;
    std::wstring data_folder;
    std::array<const wchar_t*, 1> folders{};
    Ngx::FeatureInfo feature_info{};
    Ngx::Parameters* capabilities{}; ///< Also for the queries, which leave their answers in it
    Ngx::Parameters* parameters{};   ///< Of the features
    std::map<u32, Viewport> viewports;
};

State& GetState() {
    static State state;
    return state;
}

int LogLevel() {
    const char* const value = std::getenv("EDEN_NX2_DLSS_LOG");
    return value ? std::atoi(value) : 0;
}

void LogFromNgx(const char* message, s32, s32) {
    std::string_view text{message ? message : ""};
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    LOG_INFO(Render_Vulkan, "NGX: {}", text);
}

/// How NGX gets a folder. It looks behind links and only opens ASCII paths, so there is nothing for
/// a folder with other letters.
std::optional<std::wstring> NgxPath(const std::filesystem::path& folder) {
    std::error_code ec;
    std::filesystem::path real = std::filesystem::weakly_canonical(folder, ec);
    if (ec) {
        real = folder;
    }
    const std::string& path = real.native();
    if (std::ranges::any_of(path, [](char letter) { return static_cast<u8>(letter) > 0x7F; })) {
        return std::nullopt;
    }
    return std::wstring{path.begin(), path.end()};
}

/// Why NGX has no DLSS for the device it runs on, for the log.
std::string UnavailableReason(const Ngx::Parameters& capabilities) {
    int needs_driver{};
    capabilities.Get("SuperSampling.NeedsUpdatedDriver", &needs_driver);
    if (needs_driver != 0) {
        int major{};
        int minor{};
        capabilities.Get("SuperSampling.MinDriverVersionMajor", &major);
        capabilities.Get("SuperSampling.MinDriverVersionMinor", &minor);
        return fmt::format("it needs NVIDIA driver {}.{:02} or newer", major, minor);
    }
    if (const DlssFiles files = FindDlssFiles(); files.model.empty()) {
        return fmt::format("there is no {}* in {} (the Graphics settings can download it)",
                           MODEL_PREFIX, Common::FS::PathToUTF8String(files.folder));
    }
    int result{};
    capabilities.Get("SuperSampling.FeatureInitResult", &result);
    return fmt::format("this GPU, driver or DLSS file doesn't support it (NGX result {:#x})",
                       static_cast<u32>(result));
}

FeatureSettings SettingsFor(const sl::DLSSOptions& options, const sl::Constants& constants) {
    // Lichii has no exposure texture to give, and Streamline turns auto exposure on then.
    s32 flags = Ngx::MOTION_AT_RENDER_SIZE | Ngx::AUTO_EXPOSURE;
    if (options.colorBuffersHDR == sl::eTrue) {
        flags |= Ngx::HDR_COLOR;
    }
    if (constants.depthInverted == sl::eTrue) {
        flags |= Ngx::DEPTH_INVERTED;
    }
    if (constants.motionVectorsJittered == sl::eTrue) {
        flags |= Ngx::MOTION_JITTERED;
    }
    return {
        .output_width = options.outputWidth,
        .output_height = options.outputHeight,
        // Streamline's modes are NGX's with "off" in front.
        .quality = static_cast<s32>(options.mode) - 1,
        .flags = flags,
        .presets{
            static_cast<u32>(options.dlaaPreset),
            static_cast<u32>(options.qualityPreset),
            static_cast<u32>(options.balancedPreset),
            static_cast<u32>(options.performancePreset),
            static_cast<u32>(options.ultraPerformancePreset),
        },
    };
}

Ngx::ImageResource Image(const sl::ResourceTag& tag, bool writable) {
    const sl::Resource& resource = *tag.resource;
    const VkFormat format = static_cast<VkFormat>(resource.nativeFormat);
    const VkImageAspectFlags aspect =
        vkuFormatHasDepth(format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    return {
        .view = static_cast<VkImageView>(resource.view),
        .image = static_cast<VkImage>(resource.native),
        .range = {aspect, 0, resource.mipLevels, 0, resource.arrayLayers},
        .format = format,
        .width = resource.width,
        .height = resource.height,
        .writable = writable,
    };
}

void ReleaseFeature(Viewport& viewport) {
    if (viewport.feature) {
        GetState().ngx->release_feature(viewport.feature);
        viewport.feature = nullptr;
    }
}

sl::Result GetOptimalSettings(const sl::DLSSOptions& options, sl::DLSSOptimalSettings& settings) {
    Ngx::Parameters& query = *GetState().capabilities;
    void* callback{};
    query.Get("DLSSOptimalSettingsCallback", &callback);
    if (!callback) {
        return sl::Result::eErrorNGXFailed;
    }
    query.Set("Width", options.outputWidth);
    query.Set("Height", options.outputHeight);
    query.Set("PerfQualityValue", static_cast<int>(options.mode) - 1);
    query.Set("RTXValue", 0);
    if (!Ngx::Succeeded(reinterpret_cast<Ngx::Result (*)(Ngx::Parameters*)>(callback)(&query))) {
        return sl::Result::eErrorNGXFailed;
    }
    query.Get("OutWidth", &settings.optimalRenderWidth);
    query.Get("OutHeight", &settings.optimalRenderHeight);
    query.Get("DLSS.Get.Dynamic.Min.Render.Width", &settings.renderWidthMin);
    query.Get("DLSS.Get.Dynamic.Min.Render.Height", &settings.renderHeightMin);
    query.Get("DLSS.Get.Dynamic.Max.Render.Width", &settings.renderWidthMax);
    query.Get("DLSS.Get.Dynamic.Max.Render.Height", &settings.renderHeightMax);
    // No size: the DLSS file doesn't have the mode.
    return settings.optimalRenderWidth != 0 && settings.optimalRenderHeight != 0
               ? sl::Result::eOk
               : sl::Result::eErrorInvalidParameter;
}

sl::Result SetOptions(const sl::ViewportHandle& viewport, const sl::DLSSOptions& options) {
    GetState().viewports[viewport].options = options;
    return sl::Result::eOk;
}

sl::Result GetFeatureState(const sl::ViewportHandle&, sl::DLSSState& dlss) {
    Ngx::Parameters& query = *GetState().capabilities;
    void* callback{};
    query.Get("DLSSGetStatsCallback", &callback);
    if (!callback ||
        !Ngx::Succeeded(reinterpret_cast<Ngx::Result (*)(Ngx::Parameters*)>(callback)(&query))) {
        return sl::Result::eErrorNGXFailed;
    }
    unsigned long long bytes{};
    query.Get("SizeInBytes", &bytes);
    dlss.estimatedVRAMUsageInBytes = bytes;
    return sl::Result::eOk;
}

sl::Result GetFeatureFunction(sl::Feature, const char* name, void*& function) {
    const std::string_view wanted{name};
    if (wanted == "slDLSSSetOptions") {
        function = reinterpret_cast<void*>(&SetOptions);
    } else if (wanted == "slDLSSGetOptimalSettings") {
        function = reinterpret_cast<void*>(&GetOptimalSettings);
    } else if (wanted == "slDLSSGetState") {
        function = reinterpret_cast<void*>(&GetFeatureState);
    } else {
        return sl::Result::eErrorFeatureNotSupported;
    }
    return sl::Result::eOk;
}

sl::Result GetNewFrameToken(sl::FrameToken*& token, const uint32_t* index) {
    struct Token final : sl::FrameToken {
        operator uint32_t() const override {
            return index;
        }
        u32 index{};
    };
    static Token current;
    current.index = index ? *index : current.index + 1;
    token = &current;
    return sl::Result::eOk;
}

sl::Result SetConstants(const sl::Constants& constants, const sl::FrameToken&,
                        const sl::ViewportHandle& viewport) {
    GetState().viewports[viewport].constants = constants;
    return sl::Result::eOk;
}

/// Makes the viewport's feature, or keeps the one it has while that still fits.
sl::Result PrepareFeature(Viewport& viewport, VkCommandBuffer cmdbuf) {
    const FeatureSettings settings = SettingsFor(viewport.options, viewport.constants);
    if (viewport.feature && viewport.feature_settings == settings) {
        return sl::Result::eOk;
    }
    sl::DLSSOptimalSettings optimal{};
    if (const sl::Result result = GetOptimalSettings(viewport.options, optimal);
        result != sl::Result::eOk) {
        return result;
    }
    // The upscaler has waited for the GPU: it does before it changes any of the settings.
    ReleaseFeature(viewport);
    State& state = GetState();
    Ngx::Parameters& parameters = *state.parameters;
    parameters.Reset();
    parameters.Set("CreationNodeMask", 1);
    parameters.Set("VisibilityNodeMask", 1);
    parameters.Set("Width", optimal.optimalRenderWidth);
    parameters.Set("Height", optimal.optimalRenderHeight);
    parameters.Set("OutWidth", settings.output_width);
    parameters.Set("OutHeight", settings.output_height);
    parameters.Set("PerfQualityValue", settings.quality);
    parameters.Set("DLSS.Feature.Create.Flags", settings.flags);
    parameters.Set("FreeMemOnReleaseFeature", 1);
    for (size_t i = 0; i < PRESET_HINTS.size(); ++i) {
        parameters.Set(PRESET_HINTS[i], settings.presets[i]);
    }
    const auto start = std::chrono::steady_clock::now();
    if (const Ngx::Result result = state.ngx->create_feature(
            state.device, cmdbuf, Ngx::SUPER_SAMPLING, &parameters, &viewport.feature);
        !Ngx::Succeeded(result)) {
        LOG_ERROR(Render_Vulkan, "NVIDIA DLSS: NGX can't make the feature for {}x{} ({:#x})",
                  settings.output_width, settings.output_height, result);
        viewport.feature = nullptr;
        return sl::Result::eErrorNGXFailed;
    }
    viewport.feature_settings = settings;
    LOG_INFO(Render_Vulkan, "NVIDIA DLSS: NGX made the feature in {} ms",
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - start)
                 .count());
    return sl::Result::eOk;
}

sl::Result EvaluateFeature(sl::Feature, const sl::FrameToken&, const sl::BaseStructure** inputs,
                           uint32_t num_inputs, sl::CommandBuffer* command_buffer) {
    const sl::ViewportHandle* id{};
    const sl::ResourceTag* color{};
    const sl::ResourceTag* depth{};
    const sl::ResourceTag* motion{};
    const sl::ResourceTag* output{};
    for (const sl::BaseStructure* const input : std::span{inputs, num_inputs}) {
        if (input->structType == sl::ViewportHandle::s_structType) {
            id = static_cast<const sl::ViewportHandle*>(input);
        } else if (input->structType == sl::ResourceTag::s_structType) {
            const auto* const tag = static_cast<const sl::ResourceTag*>(input);
            switch (tag->type) {
            case sl::kBufferTypeScalingInputColor:
                color = tag;
                break;
            case sl::kBufferTypeDepth:
                depth = tag;
                break;
            case sl::kBufferTypeMotionVectors:
                motion = tag;
                break;
            case sl::kBufferTypeScalingOutputColor:
                output = tag;
                break;
            }
        }
    }
    if (!id || !color || !depth || !motion || !output) {
        return sl::Result::eErrorMissingInputParameter;
    }
    State& state = GetState();
    Viewport& viewport = state.viewports[*id];
    const auto cmdbuf = reinterpret_cast<VkCommandBuffer>(command_buffer);
    if (const sl::Result result = PrepareFeature(viewport, cmdbuf); result != sl::Result::eOk) {
        return result;
    }

    Ngx::ImageResource color_image = Image(*color, false);
    Ngx::ImageResource depth_image = Image(*depth, false);
    Ngx::ImageResource motion_image = Image(*motion, false);
    Ngx::ImageResource output_image = Image(*output, true);
    const sl::Extent& render = color->extent;
    const sl::Constants& constants = viewport.constants;
    Ngx::Parameters& parameters = *state.parameters;
    parameters.Set("Color", static_cast<void*>(&color_image));
    parameters.Set("Depth", static_cast<void*>(&depth_image));
    parameters.Set("MotionVectors", static_cast<void*>(&motion_image));
    parameters.Set("Output", static_cast<void*>(&output_image));
    parameters.Set("Reset", constants.reset == sl::eTrue ? 1 : 0);
    parameters.Set("Jitter.Offset.X", constants.jitterOffset.x);
    parameters.Set("Jitter.Offset.Y", constants.jitterOffset.y);
    // Streamline's motion is in screens, NGX's in render pixels.
    parameters.Set("MV.Scale.X", constants.mvecScale.x * static_cast<f32>(render.width));
    parameters.Set("MV.Scale.Y", constants.mvecScale.y * static_cast<f32>(render.height));
    parameters.Set("DLSS.Pre.Exposure", viewport.options.preExposure);
    parameters.Set("DLSS.Exposure.Scale", viewport.options.exposureScale);
    parameters.Set("Sharpness", 0.0f);
    parameters.Set("DLSS.Input.Color.Subrect.Base.X", render.left);
    parameters.Set("DLSS.Input.Color.Subrect.Base.Y", render.top);
    parameters.Set("DLSS.Input.Depth.Subrect.Base.X", depth->extent.left);
    parameters.Set("DLSS.Input.Depth.Subrect.Base.Y", depth->extent.top);
    parameters.Set("DLSS.Input.MV.Subrect.Base.X", motion->extent.left);
    parameters.Set("DLSS.Input.MV.Subrect.Base.Y", motion->extent.top);
    parameters.Set("DLSS.Output.Subrect.Base.X", output->extent.left);
    parameters.Set("DLSS.Output.Subrect.Base.Y", output->extent.top);
    parameters.Set("DLSS.Render.Subrect.Dimensions.Width", render.width);
    parameters.Set("DLSS.Render.Subrect.Dimensions.Height", render.height);
    if (const Ngx::Result result =
            state.ngx->evaluate_feature(cmdbuf, viewport.feature, &parameters, nullptr);
        !Ngx::Succeeded(result)) {
        LOG_ERROR(Render_Vulkan, "NVIDIA DLSS: NGX can't evaluate the frame ({:#x})", result);
        return sl::Result::eErrorNGXFailed;
    }
    return sl::Result::eOk;
}

sl::Result FreeResources(sl::Feature, const sl::ViewportHandle& viewport) {
    State& state = GetState();
    if (const auto it = state.viewports.find(viewport); it != state.viewports.end()) {
        ReleaseFeature(it->second);
        state.viewports.erase(it);
    }
    return sl::Result::eOk;
}

} // Anonymous namespace

std::filesystem::path UserFolder() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::StreamlineDir);
}

DlssFiles FindDlssFiles() {
    DlssFiles files;
    files.folder = UserFolder();
    std::vector<std::filesystem::path> folders{files.folder};
    if (const char* const folder = std::getenv("EDEN_STREAMLINE_DIR"); folder && *folder) {
        folders.insert(folders.begin(), folder);
    }
    for (const std::filesystem::path& folder : folders) {
        std::error_code ec;
        // Stepped by hand: a range-for's step throws when the folder can't be read further.
        for (std::filesystem::directory_iterator it{folder, ec}, end; !ec && it != end;
             it.increment(ec)) {
            const auto& entry = *it;
            const std::string name = Common::FS::PathToUTF8String(entry.path().filename());
            std::error_code file_ec;
            if (!name.starts_with(MODEL_PREFIX) || !entry.is_regular_file(file_ec)) {
                continue;
            }
            // What a download that was cut short leaves has more than digits and points. NGX tries
            // the names in the order of their text, 310.9 before 310.10.
            const std::string version = name.substr(MODEL_PREFIX.size());
            if (version.find_first_not_of("0123456789.") == std::string::npos &&
                version > files.model_version) {
                files.folder = folder;
                files.model = entry.path();
                files.model_version = version;
            }
        }
        if (!files.model.empty()) {
            break;
        }
    }
    files.unusable_folder = !NgxPath(files.folder);
    return files;
}

bool Start(void*) {
    if (!Settings::values.nvidia_dlss.GetValue()) {
        Stop(); // after a renderer that never got its device
        return false;
    }
    State& state = GetState();
    if (state.started) {
        return true;
    }
    if (!state.ngx) {
        state.ngx = Ngx::Load();
    }
    if (!state.ngx) {
        LOG_WARNING(Render_Vulkan, "NVIDIA DLSS is on, but there is no NVIDIA driver with NGX; "
                                   "using FSR 3.1");
        return false;
    }
    u32 num_instance{};
    u32 num_device{};
    const char** instance_names{};
    const char** device_names{};
    if (const Ngx::Result result = state.ngx->required_extensions(&num_instance, &instance_names,
                                                                  &num_device, &device_names);
        !Ngx::Succeeded(result)) {
        LOG_WARNING(Render_Vulkan,
                    "NVIDIA DLSS is off: NGX doesn't name its Vulkan extensions ({:#x}); using FSR "
                    "3.1",
                    result);
        return false;
    }
    state.instance_extensions.assign(instance_names, instance_names + num_instance);
    state.device_extensions.assign(device_names, device_names + num_device);
    state.started = true;
    return true;
}

bool WantsDevice() {
    const State& state = GetState();
    return state.started && !state.device;
}

std::vector<std::string> InstanceExtensions() {
    const State& state = GetState();
    return state.started ? state.instance_extensions : std::vector<std::string>{};
}

std::vector<std::string> DeviceExtensions() {
    const State& state = GetState();
    return state.started ? state.device_extensions : std::vector<std::string>{};
}

bool AttachDevice(VkInstance instance, VkPhysicalDevice physical, VkDevice device, u32, u32,
                  vk::DeviceDispatch& dld) {
    State& state = GetState();
    if (!WantsDevice()) {
        return false;
    }
    const auto fail = [](std::string_view reason) {
        LOG_WARNING(Render_Vulkan, "NVIDIA DLSS is off: {}; using FSR 3.1", reason);
        Stop();
        return false;
    };
    const DlssFiles files = FindDlssFiles();
    std::optional<std::wstring> folder = NgxPath(files.folder);
    if (!folder) {
        return fail(
            fmt::format("NVIDIA's driver can't open {}, whose real path has letters outside ASCII",
                        Common::FS::PathToUTF8String(files.folder)));
    }
    state.folder = std::move(*folder);
    state.folders = {state.folder.c_str()};
    // NVIDIA asks for write access to the folder for NGX's data. EDEN_STREAMLINE_DIR may be
    // read-only, so that is the user's folder, if NGX can open it.
    std::error_code ec;
    std::filesystem::create_directories(UserFolder(), ec);
    state.data_folder = NgxPath(UserFolder()).value_or(state.folder);
    state.feature_info = {
        .paths = state.folders.data(),
        .path_count = static_cast<u32>(state.folders.size()),
        .log = LogLevel() > 0 ? LogFromNgx : nullptr,
        .log_level = std::clamp(LogLevel(), 0, 2),
        .log_only_to_callback = true,
    };
    if (const Ngx::Result result =
            state.ngx->init(PROJECT_ID, Ngx::CUSTOM_ENGINE, "1.0", state.data_folder.c_str(),
                            instance, physical, device, dld.vkGetInstanceProcAddr,
                            dld.vkGetDeviceProcAddr, Ngx::SDK_VERSION, &state.feature_info);
        !Ngx::Succeeded(result)) {
        return fail(fmt::format("NGX didn't start ({:#x})", result));
    }
    state.device = device;
    if (const Ngx::Result result = state.ngx->get_capability_parameters(&state.capabilities);
        !Ngx::Succeeded(result) || !state.capabilities) {
        return fail(fmt::format("NGX doesn't say what it can do ({:#x})", result));
    }
    int available{};
    state.capabilities->Get("SuperSampling.Available", &available);
    if (available == 0) {
        return fail(UnavailableReason(*state.capabilities));
    }
    if (const Ngx::Result result = state.ngx->allocate_parameters(&state.parameters);
        !Ngx::Succeeded(result) || !state.parameters) {
        return fail(fmt::format("NGX has no parameters for it ({:#x})", result));
    }
    LOG_INFO(Render_Vulkan, "NVIDIA DLSS is available through the driver's NGX (DLSS file: {})",
             files.model.empty() ? "none" : files.model_version);
    return true;
}

bool IsDlssAvailable() {
    return GetState().parameters != nullptr;
}

void Stop() {
    State& state = GetState();
    if (!state.started) {
        return;
    }
    for (auto& [id, viewport] : state.viewports) {
        ReleaseFeature(viewport);
    }
    state.viewports.clear();
    for (Ngx::Parameters** const parameters : {&state.parameters, &state.capabilities}) {
        if (*parameters) {
            state.ngx->destroy_parameters(*parameters);
            *parameters = nullptr;
        }
    }
    if (state.device) {
        s32 in_use{};
        const Ngx::Result result = state.ngx->shutdown(state.device, &in_use);
        LOG_INFO(Render_Vulkan, "NVIDIA DLSS: NGX stopped ({:#x})", result);
        state.device = nullptr;
    }
    state.started = false;
}

const Api& GetApi() {
    static constexpr Api api{
        .get_feature_function = GetFeatureFunction,
        .get_new_frame_token = GetNewFrameToken,
        .set_constants = SetConstants,
        .evaluate_feature = EvaluateFeature,
        .free_resources = FreeResources,
    };
    return api;
}

// DLSS Frame Generation comes with Streamline (HAS_DLSSG), so there is none here.

bool FrameGenPending() {
    return false;
}

void DropFrameGen(std::string_view) {}

QueueCounts ExtraQueues() {
    return {};
}

std::vector<std::string> FrameGenDeviceFeatures() {
    return {};
}

bool FrameGenSession() {
    return false;
}

bool FrameGenActive() {
    return false;
}

VkSurfaceKHR CreateFrameGenSurface(VkInstance, void*) {
    return VK_NULL_HANDLE;
}

void DisableFrameGen(std::string_view) {}

} // namespace Vulkan::Streamline
