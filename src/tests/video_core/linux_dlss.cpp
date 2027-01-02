// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// NVIDIA DLSS on Linux (streamline_ngx.cpp) with a stand-in for the driver's NGX library, on any
// Vulkan device.

#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <dlfcn.h>

// Values of Tests::NgxValue in failure messages
#define CATCH_CONFIG_ENABLE_VARIANT_STRINGMAKER
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_tostring.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/temp_dir.h"
#include "tests/common/test_log.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

// Last: on Linux the Vulkan headers bring Xlib's macros, which break enumerators in the others.
#include "tests/video_core/fake_ngx.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_streamline_dlss.h"
#include "video_core/vulkan_common/streamline.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

namespace Ngx = Vulkan::Ngx;
namespace Streamline = Vulkan::Streamline;
using Common::FS::EdenPath;
using Quality = Settings::NvidiaDlssQuality;
using Preset = Settings::NvidiaDlssPreset;
using VideoCore::Tests::VulkanTestDevice;
using Vulkan::StreamlineDlssUpscaler;

/// Sets an environment variable, or clears it, and puts back what the tests inherited.
class Environment {
public:
    explicit Environment(const char* name_, const std::filesystem::path& value = {}) : name{name_} {
        if (const char* const inherited = std::getenv(name)) {
            previous = inherited;
        }
        if (value.empty()) {
            unsetenv(name);
        } else {
            setenv(name, value.c_str(), 1);
        }
    }
    ~Environment() {
        if (previous) {
            setenv(name, previous->c_str(), 1);
        } else {
            unsetenv(name);
        }
    }

private:
    const char* name;
    std::optional<std::string> previous;
};

/// The stand-in instead of the driver's library, the DLSS setting on, and a user folder of its own.
class FakeDriver {
public:
    FakeDriver() {
        // It carries the driver library's name, so loading that name finds this one from now on.
        void* const library = dlopen(FAKE_NGX_LIBRARY, RTLD_NOW);
        REQUIRE(library);
        fake = reinterpret_cast<Tests::FakeNgx* (*)()>(dlsym(library, "GetFakeNgx"))();
        *fake = {};
        Common::FS::SetEdenPath(EdenPath::StreamlineDir, folder.Path());
        Settings::values.nvidia_dlss.SetValue(true);
    }
    ~FakeDriver() {
        Streamline::Stop();
        Settings::values.nvidia_dlss.SetValue(false);
        Tests::RestoreEdenPath(EdenPath::StreamlineDir, previous_folder);
    }

    Tests::FakeNgx* operator->() const {
        return fake;
    }

    const Tests::FakeNgx* Get() const {
        return fake;
    }

    const std::filesystem::path& Folder() const {
        return folder.Path();
    }

private:
    Tests::FakeNgx* fake{};
    Environment no_inherited_folder{"EDEN_STREAMLINE_DIR"};
    Environment no_inherited_hdr{"EDEN_NX2_DLSS_HDR"};
    Environment no_inherited_exposure{"EDEN_NX2_DLSS_AUTO_EXPOSURE"};
    // NVIDIA's driver can't open a folder whose path has letters outside ASCII.
    Environment ascii_temporary_folder{"TMPDIR", "/tmp"};
    Tests::TempDir folder{"lichii-dlss"};
    std::filesystem::path previous_folder = Common::FS::GetEdenPath(EdenPath::StreamlineDir);
};

void Touch(const std::filesystem::path& file) {
    std::ofstream{file} << "DLSS";
}

/// The renderer's upscaler on the stand-in, with the images of a game's frame.
class Upscaling {
public:
    struct Target {
        Target(Upscaling& owner, VkFormat format, VkExtent2D size, VkImageUsageFlags usage,
               VkImageAspectFlags aspect)
            : image{owner.allocator.CreateImage(VkImageCreateInfo{
                  .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                  .imageType = VK_IMAGE_TYPE_2D,
                  .format = format,
                  .extent = {size.width, size.height, 1},
                  .mipLevels = 1,
                  .arrayLayers = 1,
                  .samples = VK_SAMPLE_COUNT_1_BIT,
                  .tiling = VK_IMAGE_TILING_OPTIMAL,
                  .usage = VK_IMAGE_USAGE_SAMPLED_BIT | usage,
                  .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                  .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
              })},
              view{owner.test.device->GetLogical().CreateImageView(VkImageViewCreateInfo{
                  .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                  .image = *image,
                  .viewType = VK_IMAGE_VIEW_TYPE_2D,
                  .format = format,
                  .subresourceRange = {aspect, 0, 1, 0, 1},
              })},
              handles{*view, *image, format, {aspect, 0, 1, 0, 1}, aspect} {
            // The upscaler takes its inputs in GENERAL, as the renderer keeps them.
            owner.scheduler.RequestOutsideRenderPassOperationContext();
            owner.scheduler.Record([target = handles](Vulkan::vk::CommandBuffer cmdbuf) {
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                                       VkImageMemoryBarrier{
                                           .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
                                           .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                           .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                           .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                           .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                           .image = target.image,
                                           .subresourceRange = target.range,
                                       });
            });
        }

        Vulkan::vk::Image image;
        Vulkan::vk::ImageView view;
        StreamlineDlssUpscaler::Image handles;
    };

    static void Choose(Quality quality, Preset preset) {
        Settings::values.nvidia_dlss_quality.SetValue(quality);
        Settings::values.nvidia_dlss_preset.SetValue(preset);
        Settings::RefreshNvidiaDlssRuntimeSettings();
    }

    ~Upscaling() {
        Choose(Quality::Automatic, Preset::M);
    }

    /// A frame like Ocarina's: tonemapped colour, standard depth in a larger image, motion in
    /// render pixels.
    StreamlineDlssUpscaler::Inputs OcarinaFrame() const {
        return {
            .color = color.handles,
            .depth = depth.handles,
            .motion_vectors = motion.handles,
            .render_size = RENDER,
            .upscale_size = OUTPUT,
            .jitter = {0.25f, -0.125f},
            .motion_vector_scale = {1.0f, 1.0f},
            .reset = false,
            .depth_inverted = false,
            .hdr = false,
            .depth_size = PADDED_DEPTH,
        };
    }

    /// A frame like Fire Emblem's: linear HDR colour, reversed depth, motion in screens.
    StreamlineDlssUpscaler::Inputs FireEmblemFrame() const {
        return {
            .color = color.handles,
            .depth = depth.handles,
            .motion_vectors = motion.handles,
            .render_size = RENDER,
            .upscale_size = OUTPUT,
            .jitter = {-0.5f, 0.375f},
            .motion_vector_scale = {1280.0f, 720.0f},
            .reset = false,
        };
    }

    /// Runs a frame to its end on the GPU.
    bool Run(const StreamlineDlssUpscaler::Inputs& frame) {
        const bool taken = upscaler.Upscale(frame);
        scheduler.Finish();
        return taken;
    }

    /// The output's first texel, as four half floats.
    u64 OutputTexel() {
        auto buffer =
            Vulkan::CreateWrappedBuffer(allocator, sizeof(u64), Vulkan::MemoryUsage::Download);
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([&](Vulkan::vk::CommandBuffer cmdbuf) {
            Vulkan::DownloadColorImage(cmdbuf, upscaler.OutputImage(), *buffer, {1, 1, 1});
        });
        scheduler.Finish();
        buffer.Invalidate();
        u64 texel{};
        std::memcpy(&texel, buffer.Mapped().data(), sizeof(texel));
        return texel;
    }

    static constexpr VkExtent2D RENDER{1280, 720};
    static constexpr VkExtent2D OUTPUT{1920, 1080};
    static constexpr VkExtent2D PADDED_DEPTH{1366, 768};

    FakeDriver driver;
    bool started = Streamline::Start(nullptr); // before there is a device
    VulkanTestDevice test;
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    Target color{*this, VK_FORMAT_R16G16B16A16_SFLOAT, RENDER, 0, VK_IMAGE_ASPECT_COLOR_BIT};
    Target depth{*this, VK_FORMAT_D32_SFLOAT, PADDED_DEPTH,
                 VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT};
    Target motion{*this, VK_FORMAT_R16G16_SFLOAT, RENDER, 0, VK_IMAGE_ASPECT_COLOR_BIT};
    StreamlineDlssUpscaler upscaler{*test.device, scheduler, allocator};
};

// FAKE_NGX_COLOR as half floats
constexpr u64 EVALUATED = 0x3C00'3A00'3800'3400;

void CheckValues(const Tests::NgxValues& given, const Tests::NgxValues& expected) {
    for (const auto& [name, value] : expected) {
        INFO(name);
        REQUIRE(given.contains(name));
        CHECK(given.at(name) == value);
    }
}

void CheckImage(const Ngx::ImageResource& given, const StreamlineDlssUpscaler::Image& expected,
                VkExtent2D size, bool writable) {
    CHECK(given.type == 0);
    CHECK(given.view == expected.view);
    CHECK(given.image == expected.image);
    CHECK(given.format == expected.format);
    CHECK(given.range.aspectMask == expected.range.aspectMask);
    CHECK(given.range.baseMipLevel == 0);
    CHECK(given.range.levelCount == 1);
    CHECK(given.range.baseArrayLayer == 0);
    CHECK(given.range.layerCount == 1);
    CHECK(given.width == size.width);
    CHECK(given.height == size.height);
    CHECK(given.writable == writable);
}

} // Anonymous namespace

TEST_CASE("NGX loads from a library that has all of it", "[linux_dlss]") {
    CHECK_FALSE(Ngx::Load("libnvidia-ngx-not-installed.so.1"));
    CHECK_FALSE(Ngx::Load("libc.so.6"));
    CHECK(Ngx::Load(FAKE_NGX_LIBRARY));
}

TEST_CASE("DLSS is available on Linux when the driver's NGX has it", "[linux_dlss]") {
    const FakeDriver driver;
    REQUIRE(Streamline::Start(nullptr));
    {
        const VulkanTestDevice test;
        CHECK(Streamline::IsDlssAvailable());
        CHECK(driver->starts == 1);
        CHECK(driver->shutdowns == 0);
    }
    CHECK_FALSE(Streamline::IsDlssAvailable());
    CHECK(driver->shutdowns == 1);
    CHECK(driver->parameters == 0);
}

TEST_CASE("NGX looks for DLSS in the user's folder", "[linux_dlss]") {
    const FakeDriver driver;
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    const std::wstring folder = std::filesystem::canonical(driver.Folder()).wstring();
    CHECK(driver->paths == std::vector{folder});
    CHECK(driver->data_path == folder);
}

TEST_CASE("NGX looks for DLSS in EDEN_STREAMLINE_DIR first", "[linux_dlss]") {
    const FakeDriver driver;
    const Tests::TempDir other{"lichii-dlss-other"};
    Touch(driver.Folder() / "libnvidia-ngx-dlss.so.310.9.16");
    Touch(other / "libnvidia-ngx-dlss.so.310.5.0");
    const Environment variable{"EDEN_STREAMLINE_DIR", other.Path()};
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    CHECK(driver->paths == std::vector{std::filesystem::canonical(other.Path()).wstring()});
    // NVIDIA asks for a writable folder for NGX's data, which that one may not be.
    CHECK(driver->data_path == std::filesystem::canonical(driver.Folder()).wstring());
}

TEST_CASE("NGX's data goes to the DLSS file's folder when it can't open the user's",
          "[linux_dlss]") {
    const FakeDriver driver;
    const Tests::TempDir plain{"lichii-dlss-plain"};
    Touch(plain / "libnvidia-ngx-dlss.so.310.9.16");
    const Tests::TempDir accented{"lichii-dlss-tést"};
    Common::FS::SetEdenPath(EdenPath::StreamlineDir, accented.Path());
    const Environment variable{"EDEN_STREAMLINE_DIR", plain.Path()};
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    CHECK(Streamline::IsDlssAvailable());
    CHECK(driver->data_path == std::filesystem::canonical(plain.Path()).wstring());
}

TEST_CASE("DLSS stays off in a folder that NVIDIA's driver can't open", "[linux_dlss]") {
    const FakeDriver driver;
    const Tests::TempDir accented{"lichii-dlss-tést"};
    Touch(accented / "libnvidia-ngx-dlss.so.310.9.16");
    std::filesystem::path folder = accented.Path();
    SECTION("itself") {}
    SECTION("behind a link") {
        folder = driver.Folder() / "link";
        std::filesystem::create_directory_symlink(accented.Path(), folder);
    }
    const Environment variable{"EDEN_STREAMLINE_DIR", folder};
    CHECK(Streamline::FindDlssFiles().unusable_folder);
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    CHECK_FALSE(Streamline::IsDlssAvailable());
    CHECK(driver->starts == 0);
}

TEST_CASE("Only a file counts as the DLSS file", "[linux_dlss]") {
    const FakeDriver driver;
    const std::filesystem::path name = driver.Folder() / "libnvidia-ngx-dlss.so.310.9.16";
    SECTION("not a folder of that name") {
        std::filesystem::create_directory(name);
        CHECK(Streamline::FindDlssFiles().model.empty());
    }
    SECTION("not a link to nothing") {
        std::filesystem::create_symlink(driver.Folder() / "missing", name);
        CHECK(Streamline::FindDlssFiles().model.empty());
    }
    SECTION("a link to the file") {
        Touch(driver.Folder() / "elsewhere");
        std::filesystem::create_symlink(driver.Folder() / "elsewhere", name);
        CHECK(Streamline::FindDlssFiles().model == name);
    }
}

TEST_CASE("DLSS runs from a link whose own name NVIDIA's driver can't open", "[linux_dlss]") {
    const FakeDriver driver;
    const Tests::TempDir plain{"lichii-dlss-plain"};
    Touch(plain / "libnvidia-ngx-dlss.so.310.9.16");
    std::filesystem::create_directory_symlink(plain.Path(), driver.Folder() / "tést");
    const Environment variable{"EDEN_STREAMLINE_DIR", driver.Folder() / "tést"};
    CHECK_FALSE(Streamline::FindDlssFiles().unusable_folder);
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    CHECK(Streamline::IsDlssAvailable());
    CHECK(driver->paths == std::vector{std::filesystem::canonical(plain.Path()).wstring()});
}

TEST_CASE("Of several DLSS files, the one that NGX takes is found", "[linux_dlss]") {
    const FakeDriver driver;
    CHECK(Streamline::FindDlssFiles().model.empty());
    CHECK(Streamline::FindDlssFiles().folder == driver.Folder());

    Touch(driver.Folder() / "libnvidia-ngx-dlss.so.310.9.16.kJ3xQa"); // a download cut short
    Touch(driver.Folder() / "libnvidia-ngx-dlssg.so.310.11.0");       // frame generation
    CHECK(Streamline::FindDlssFiles().model.empty());

    // It compares the names as text.
    Touch(driver.Folder() / "libnvidia-ngx-dlss.so.310.10.0");
    Touch(driver.Folder() / "libnvidia-ngx-dlss.so.310.9.16");
    CHECK(Streamline::FindDlssFiles().model == driver.Folder() / "libnvidia-ngx-dlss.so.310.9.16");
    CHECK(Streamline::FindDlssFiles().model_version == "310.9.16");
}

TEST_CASE("DLSS stays off when the driver's NGX doesn't have it", "[linux_dlss]") {
    const FakeDriver driver;
    driver->available = 0;
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    CHECK_FALSE(Streamline::IsDlssAvailable());
    CHECK(driver->shutdowns == 1);
    CHECK(driver->parameters == 0);
}

TEST_CASE("DLSS stays off when NGX doesn't start", "[linux_dlss]") {
    const FakeDriver driver;
    driver->init_result = 0xBAD00002;
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    CHECK_FALSE(Streamline::IsDlssAvailable());
    CHECK(driver->parameters == 0);
}

TEST_CASE("NGX is left alone on a device without its extensions", "[linux_dlss]") {
    // A laptop with an NVIDIA card where the game runs on the other GPU
    const FakeDriver driver;
    driver->device_extensions = {"VK_NVX_no_device_has_this"};
    REQUIRE(Streamline::Start(nullptr));
    const VulkanTestDevice test;
    CHECK_FALSE(Streamline::IsDlssAvailable());
    CHECK(driver->starts == 0);
}

TEST_CASE("NGX is left alone while the DLSS setting is off", "[linux_dlss]") {
    const FakeDriver driver;
    Settings::values.nvidia_dlss.SetValue(false);
    CHECK_FALSE(Streamline::Start(nullptr));
    CHECK_FALSE(Streamline::WantsDevice());
    CHECK(driver->questions == 0);
}

TEST_CASE("DLSS can be turned off after a renderer that never got a device", "[linux_dlss]") {
    const FakeDriver driver;
    REQUIRE(Streamline::Start(nullptr));
    Settings::values.nvidia_dlss.SetValue(false);
    CHECK_FALSE(Streamline::Start(nullptr));
    CHECK_FALSE(Streamline::WantsDevice());
}

TEST_CASE("NGX gets a frame like Ocarina's as Streamline gives it on Windows", "[linux_dlss]") {
    Upscaling dlss;
    REQUIRE(dlss.Run(dlss.OcarinaFrame()));
    REQUIRE_FALSE(dlss.upscaler.Failed());

    REQUIRE(dlss.driver->created.size() == 1);
    CHECK(dlss.driver->created[0] ==
          Tests::NgxValues{
              {"CreationNodeMask", 1},
              {"VisibilityNodeMask", 1},
              {"Width", 1280u},
              {"Height", 720u},
              {"OutWidth", 1920u},
              {"OutHeight", 1080u},
              {"PerfQualityValue", 2},           // Quality, which 1.5x is
              {"DLSS.Feature.Create.Flags", 66}, // motion at render size, auto exposure
              {"FreeMemOnReleaseFeature", 1},
              {"DLSS.Hint.Render.Preset.DLAA", 13u}, // M
              {"DLSS.Hint.Render.Preset.Quality", 13u},
              {"DLSS.Hint.Render.Preset.Balanced", 13u},
              {"DLSS.Hint.Render.Preset.Performance", 13u},
              {"DLSS.Hint.Render.Preset.UltraPerformance", 13u},
          });

    REQUIRE(dlss.driver->evaluations.size() == 1);
    const auto& evaluation = dlss.driver->evaluations[0];
    CheckValues(evaluation.values, {
                                       {"Reset", 1}, // the first frame has no history
                                       {"Jitter.Offset.X", 0.25f},
                                       {"Jitter.Offset.Y", -0.125f},
                                       {"DLSS.Pre.Exposure", 1.0f},
                                       {"DLSS.Exposure.Scale", 1.0f},
                                       {"Sharpness", 0.0f},
                                       {"DLSS.Render.Subrect.Dimensions.Width", 1280u},
                                       {"DLSS.Render.Subrect.Dimensions.Height", 720u},
                                       {"DLSS.Input.Color.Subrect.Base.X", 0u},
                                       {"DLSS.Input.Color.Subrect.Base.Y", 0u},
                                       {"DLSS.Input.Depth.Subrect.Base.X", 0u},
                                       {"DLSS.Input.Depth.Subrect.Base.Y", 0u},
                                       {"DLSS.Input.MV.Subrect.Base.X", 0u},
                                       {"DLSS.Input.MV.Subrect.Base.Y", 0u},
                                       {"DLSS.Output.Subrect.Base.X", 0u},
                                       {"DLSS.Output.Subrect.Base.Y", 0u},
                                   });
    CHECK(std::get<f32>(evaluation.values.at("MV.Scale.X")) == Catch::Approx(1.0f));
    CHECK(std::get<f32>(evaluation.values.at("MV.Scale.Y")) == Catch::Approx(1.0f));
    CheckImage(evaluation.color, dlss.color.handles, Upscaling::RENDER, false);
    CheckImage(evaluation.depth, dlss.depth.handles, Upscaling::PADDED_DEPTH, false);
    CheckImage(evaluation.motion, dlss.motion.handles, Upscaling::RENDER, false);
    CheckImage(evaluation.output,
               {dlss.upscaler.OutputView(),
                dlss.upscaler.OutputImage(),
                VK_FORMAT_R16G16B16A16_SFLOAT,
                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                VK_IMAGE_ASPECT_COLOR_BIT},
               Upscaling::OUTPUT, true);
    CHECK(dlss.OutputTexel() == EVALUATED);
}

TEST_CASE("NGX is told about HDR colour and reversed depth", "[linux_dlss]") {
    Upscaling dlss;
    REQUIRE(dlss.Run(dlss.FireEmblemFrame()));
    REQUIRE(dlss.driver->created.size() == 1);
    // HDR, motion at render size, reversed depth, auto exposure
    CHECK(std::get<int>(dlss.driver->created[0].at("DLSS.Feature.Create.Flags")) == 75);
    REQUIRE(dlss.driver->evaluations.size() == 1);
    const auto& values = dlss.driver->evaluations[0].values;
    CheckValues(values, {{"Jitter.Offset.X", -0.5f}, {"Jitter.Offset.Y", 0.375f}});
    CHECK(std::get<f32>(values.at("MV.Scale.X")) == Catch::Approx(1280.0f));
    CHECK(std::get<f32>(values.at("MV.Scale.Y")) == Catch::Approx(720.0f));
    CheckImage(dlss.driver->evaluations[0].depth, dlss.depth.handles, Upscaling::RENDER, false);
}

TEST_CASE("Every DLSS quality mode reaches NGX as its own", "[linux_dlss]") {
    struct Case {
        Quality quality;
        VkExtent2D render;
        VkExtent2D output;
        int value;
        std::array<u32, 2> made_for;
    };
    Upscaling dlss;
    for (const auto& [quality, render, output, value, made_for] : {
             Case{Quality::Native, {1280, 720}, {1280, 720}, 5, {1280, 720}},
             Case{Quality::Quality, {1280, 720}, {1920, 1080}, 2, {1280, 720}},
             Case{Quality::Balanced, {1280, 720}, {1920, 1080}, 1, {1114, 626}},
             Case{Quality::Performance, {1280, 720}, {1920, 1080}, 0, {960, 540}},
             Case{Quality::UltraPerformance, {640, 360}, {1920, 1080}, 3, {640, 360}},
         }) {
        CAPTURE(value);
        Upscaling::Choose(quality, Preset::M);
        auto frame = dlss.OcarinaFrame();
        frame.render_size = render;
        frame.upscale_size = output;
        REQUIRE(dlss.Run(frame));
        REQUIRE_FALSE(dlss.upscaler.Failed());
        // The feature is made for the mode's best size, and each frame says what it has.
        CheckValues(dlss.driver->created.back(), {
                                                     {"PerfQualityValue", value},
                                                     {"Width", made_for[0]},
                                                     {"Height", made_for[1]},
                                                 });
        CheckValues(dlss.driver->evaluations.back().values,
                    {
                        {"DLSS.Render.Subrect.Dimensions.Width", render.width},
                        {"DLSS.Render.Subrect.Dimensions.Height", render.height},
                    });
    }
}

TEST_CASE("A DLSS feature serves every frame until what it was made for changes", "[linux_dlss]") {
    Upscaling dlss;
    Upscaling::Choose(Quality::Quality, Preset::M);
    auto frame = dlss.OcarinaFrame();
    const auto run = [&](size_t features_made, int reset) {
        REQUIRE(dlss.Run(frame));
        REQUIRE_FALSE(dlss.upscaler.Failed());
        CHECK(dlss.driver->created.size() == features_made);
        CHECK(dlss.driver->features == 1);
        CheckValues(dlss.driver->evaluations.back().values, {{"Reset", reset}});
    };
    run(1, 1);
    run(1, 0);
    frame.render_size = {1200, 676}; // the game's dynamic resolution, within the mode's range
    run(1, 1);
    run(1, 0);
    Upscaling::Choose(Quality::Quality, Preset::K);
    run(2, 1);
    CHECK(std::get<u32>(dlss.driver->created[1].at("DLSS.Hint.Render.Preset.Quality")) == 11);
    run(2, 0);
    frame.depth_inverted = true;
    run(3, 1);
    run(3, 0);
    frame.hdr = true;
    run(4, 1);
}

TEST_CASE("The GPU is done with a DLSS feature before it goes", "[linux_dlss]") {
    std::optional<bool> done;
    Upscaling dlss;
    REQUIRE(dlss.upscaler.Upscale(dlss.OcarinaFrame()));
    const u64 first_frame = dlss.scheduler.CurrentTick();
    dlss.driver->releasing = [&, first_frame] { done = dlss.scheduler.IsFree(first_frame); };
    auto frame = dlss.OcarinaFrame();
    SECTION("for another preset") {
        Upscaling::Choose(Quality::Automatic, Preset::K);
    }
    SECTION("for another output size") {
        frame.upscale_size = {1706, 960};
    }
    SECTION("for reversed depth") {
        frame.depth_inverted = true;
    }
    REQUIRE(dlss.Run(frame));
    dlss.driver->releasing = {};
    CHECK(done == true);
}

TEST_CASE("DLSS gives up for the session when NGX fails", "[linux_dlss]") {
    Upscaling dlss;
    SECTION("making the feature") {
        dlss.driver->create_result = 0xBAD00002;
    }
    SECTION("evaluating a frame") {
        dlss.driver->evaluate_result = 0xBAD0000D;
    }
    // Recording is asynchronous, so the frame it fails on is taken, and shows black.
    REQUIRE(dlss.Run(dlss.OcarinaFrame()));
    CHECK(dlss.upscaler.Failed());
    CHECK(dlss.OutputTexel() == 0);
    CHECK_FALSE(dlss.Run(dlss.OcarinaFrame()));
}

TEST_CASE("The upscaler gives its DLSS feature back", "[linux_dlss]") {
    const Tests::FakeNgx* fake{};
    {
        Upscaling dlss;
        fake = dlss.driver.Get();
        REQUIRE(dlss.Run(dlss.OcarinaFrame()));
        CHECK(fake->features == 1);
    }
    CHECK(fake->features == 0);
    CHECK(fake->parameters == 0);
    CHECK(fake->shutdowns == 1);
}

// On the real thing, which only asks and draws nothing: VK_DRIVER_FILES=<NVIDIA's Vulkan driver>
// tests "[.nvidia_dlss]". EDEN_STREAMLINE_DIR is the folder of NVIDIA's libnvidia-ngx-dlss.so.*,
// without which the driver should say that it has no DLSS.
TEST_CASE("NVIDIA's driver says whether it has DLSS", "[.nvidia_dlss]") {
    // Loading the driver's library by name finds the stand-in once another test has loaded it.
    if (dlopen(FAKE_NGX_LIBRARY, RTLD_NOW | RTLD_NOLOAD)) {
        SKIP("Run this test alone: the stand-in for NVIDIA's library is loaded in this process");
    }
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(1000);
    Settings::values.nvidia_dlss.SetValue(true);
    {
        REQUIRE(Streamline::Start(nullptr));
        const VulkanTestDevice test;
        INFO(test.device->GetModelName());
        const auto files = Streamline::FindDlssFiles();
        if (files.model.empty() || files.unusable_folder) {
            CHECK_FALSE(Streamline::IsDlssAvailable());
        } else if (!Streamline::IsDlssAvailable()) {
            WARN("The driver offers no DLSS on this GPU; the lines below say why");
        }
    }
    CHECK_FALSE(Streamline::IsDlssAvailable());
    Settings::values.nvidia_dlss.SetValue(false);
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("DLSS") != std::string::npos ||
            line.text.find("NGX") != std::string::npos) {
            WARN(line.text);
        }
    }
    Common::Log::SetRingCapacity(0);
}
