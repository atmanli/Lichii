// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Without nullDescriptor, a texture the game leaves unbound is a placeholder image. A shader may
// declare it as any type, so each type needs a view of its own, and all of them read as zeros.

#include <array>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sirit/sirit.h>

#include "video_core/texture_cache/image_base.h"

// Last: on Linux the Vulkan headers bring Xlib's macros, which break enumerators in the others.
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using Shader::ImageFormat;
using Shader::TextureType;
using Sirit::Id;

struct Dimension {
    TextureType type;
    std::string_view name;
    spv::Dim dim;
    bool arrayed;
    u32 coords; ///< With the layer
    VkImageViewType view_type;
};
constexpr std::array Dimensions{
    Dimension{TextureType::Color1D, "1D", spv::Dim::Dim1D, false, 1, VK_IMAGE_VIEW_TYPE_1D},
    Dimension{TextureType::ColorArray1D, "1D array", spv::Dim::Dim1D, true, 2,
              VK_IMAGE_VIEW_TYPE_1D_ARRAY},
    Dimension{TextureType::Color2D, "2D", spv::Dim::Dim2D, false, 2, VK_IMAGE_VIEW_TYPE_2D},
    Dimension{TextureType::Color2DRect, "2D rect", spv::Dim::Dim2D, false, 2,
              VK_IMAGE_VIEW_TYPE_2D},
    Dimension{TextureType::ColorArray2D, "2D array", spv::Dim::Dim2D, true, 3,
              VK_IMAGE_VIEW_TYPE_2D_ARRAY},
    Dimension{TextureType::Color3D, "3D", spv::Dim::Dim3D, false, 3, VK_IMAGE_VIEW_TYPE_3D},
    Dimension{TextureType::ColorCube, "cube", spv::Dim::Cube, false, 3, VK_IMAGE_VIEW_TYPE_CUBE},
    Dimension{TextureType::ColorArrayCube, "cube array", spv::Dim::Cube, true, 4,
              VK_IMAGE_VIEW_TYPE_CUBE_ARRAY},
};

/// Shaders declare no storage image of the other types.
constexpr bool IsStorageType(const Dimension& dimension) {
    return dimension.dim != spv::Dim::Cube && dimension.type != TextureType::Color2DRect;
}

struct StorageFormat {
    ImageFormat format;
    std::string_view name;
    spv::ImageFormat declared;
    char scalar; ///< f, u or s
    VkFormat host;
};
constexpr std::array StorageFormats{
    StorageFormat{ImageFormat::Typeless, "typeless", spv::ImageFormat::Unknown, 'f',
                  VK_FORMAT_A8B8G8R8_UNORM_PACK32},
    StorageFormat{ImageFormat::R8_UINT, "R8_UINT", spv::ImageFormat::R8ui, 'u', VK_FORMAT_R8_UINT},
    StorageFormat{ImageFormat::R8_SINT, "R8_SINT", spv::ImageFormat::R8i, 's', VK_FORMAT_R8_SINT},
    StorageFormat{ImageFormat::R16_UINT, "R16_UINT", spv::ImageFormat::R16ui, 'u',
                  VK_FORMAT_R16_UINT},
    StorageFormat{ImageFormat::R16_SINT, "R16_SINT", spv::ImageFormat::R16i, 's',
                  VK_FORMAT_R16_SINT},
    StorageFormat{ImageFormat::R32_UINT, "R32_UINT", spv::ImageFormat::R32ui, 'u',
                  VK_FORMAT_R32_UINT},
    StorageFormat{ImageFormat::R32G32_UINT, "R32G32_UINT", spv::ImageFormat::Rg32ui, 'u',
                  VK_FORMAT_R32G32_UINT},
    StorageFormat{ImageFormat::R32G32B32A32_UINT, "R32G32B32A32_UINT", spv::ImageFormat::Rgba32ui,
                  'u', VK_FORMAT_R32G32B32A32_UINT},
};

enum class Access { Sample, Read, Write };

struct Use {
    Access access;
    Dimension dimension;
    char scalar = 'f';
    spv::ImageFormat declared = spv::ImageFormat::Unknown;
};

/// Reads one texel into binding 1, or writes ones to it.
class Program : public Sirit::Module {
public:
    explicit Program(const Use& use) : Sirit::Module{0x00010300} {
        const bool storage = use.access == Access::Read || use.access == Access::Write;
        AddCapability(spv::Capability::Shader);
        AddCapability(storage ? spv::Capability::Image1D : spv::Capability::Sampled1D);
        if (use.dimension.type == TextureType::ColorArrayCube) {
            AddCapability(spv::Capability::SampledCubeArray);
        }
        if (storage) {
            AddCapability(spv::Capability::StorageImageExtendedFormats);
        }
        if (storage && use.declared == spv::ImageFormat::Unknown) {
            AddCapability(use.access == Access::Read
                              ? spv::Capability::StorageImageReadWithoutFormat
                              : spv::Capability::StorageImageWriteWithoutFormat);
        }
        SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
        const Id f32 = Name(TypeFloat(32), "f32");
        const Id u32_ = TypeInt(32, false);
        const Id s32_ = TypeInt(32, true);
        const Id scalar = use.scalar == 'f' ? f32 : use.scalar == 'u' ? u32_ : s32_;
        const Id texel = TypeVector(scalar, 4);
        const Id words = TypeVector(u32_, 4);
        const Id image = TypeImage(scalar, use.dimension.dim, false, use.dimension.arrayed, false,
                                   storage ? 2 : 1, use.declared);
        const Id bound = storage ? image : TypeSampledImage(image);
        const Id source = AddGlobalVariable(TypePointer(spv::StorageClass::UniformConstant, bound),
                                            spv::StorageClass::UniformConstant);
        Decorate(source, spv::Decoration::DescriptorSet, 0U);
        Decorate(source, spv::Decoration::Binding, 0U);
        const Id block = TypeStruct(words);
        Decorate(block, spv::Decoration::Block);
        MemberDecorate(block, 0U, spv::Decoration::Offset, 0U);
        const Id result = AddGlobalVariable(TypePointer(spv::StorageClass::StorageBuffer, block),
                                            spv::StorageClass::StorageBuffer);
        Decorate(result, spv::Decoration::DescriptorSet, 0U);
        Decorate(result, spv::Decoration::Binding, 1U);

        const auto coords = [&](bool sampled) {
            const Id type = sampled ? f32 : s32_;
            std::vector<Id> values;
            for (u32 i = 0; i < use.dimension.coords; ++i) {
                // A cube is sampled in a direction: along x.
                const bool one = i == 0 && use.dimension.dim == spv::Dim::Cube;
                values.push_back(Constant(type, sampled ? Sirit::Literal{one ? 1.0f : 0.0f}
                                                        : Sirit::Literal{0}));
            }
            return values.size() == 1
                       ? values[0]
                       : ConstantComposite(TypeVector(type, static_cast<int>(values.size())),
                                           values);
        };
        const Id zero = Constant(f32, 0.0f);

        const Id void_type = TypeVoid();
        const Id main =
            OpFunction(void_type, spv::FunctionControlMask::MaskNone, TypeFunction(void_type));
        AddLabel();
        const Id loaded = OpLoad(bound, source);
        Id value{};
        switch (use.access) {
        case Access::Sample:
            value = OpImageSampleExplicitLod(texel, loaded, coords(true),
                                             spv::ImageOperandsMask::Lod, zero);
            break;
        case Access::Read:
            value = OpImageRead(texel, loaded, coords(false));
            break;
        case Access::Write: {
            const Id one = Constant(scalar, use.scalar == 'f'   ? Sirit::Literal{1.0f}
                                            : use.scalar == 'u' ? Sirit::Literal{1U}
                                                                : Sirit::Literal{1});
            OpImageWrite(loaded, coords(false), ConstantComposite(texel, one, one, one, one));
            const Id word = Constant(u32_, 0U);
            value = ConstantComposite(words, word, word, word, word);
            break;
        }
        }
        const Id target = OpAccessChain(TypePointer(spv::StorageClass::StorageBuffer, words),
                                        result, Constant(u32_, 0U));
        const bool cast = use.access != Access::Write && use.scalar != 'u';
        OpStore(target, cast ? OpBitcast(words, value) : value);
        OpReturn();
        OpFunctionEnd();
        AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main");
        AddExecutionMode(main, spv::ExecutionMode::LocalSize, 1U, 1U, 1U);
    }
};

// The views the device made, and the images it cleared.
std::map<VkImageView, VkImageViewCreateInfo> views;
std::set<VkImage> cleared;
PFN_vkGetDeviceProcAddr get_device_proc_addr{};
PFN_vkCreateImageView create_image_view{};
PFN_vkCmdClearColorImage clear_color_image{};
PFN_vkGetPhysicalDeviceFeatures2 get_features{};
PFN_vkGetPhysicalDeviceProperties2 get_properties{};
bool without_cube_arrays{};
bool with_broken_cubes{};

VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice device, const VkImageViewCreateInfo* info,
                                               const VkAllocationCallbacks* callbacks,
                                               VkImageView* view) {
    const VkResult result = create_image_view(device, info, callbacks, view);
    if (result == VK_SUCCESS) {
        views[*view] = *info;
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL CmdClearColorImage(VkCommandBuffer cmdbuf, VkImage image,
                                              VkImageLayout layout, const VkClearColorValue* color,
                                              u32 num_ranges,
                                              const VkImageSubresourceRange* ranges) {
    static constexpr VkClearColorValue zeros{};
    if (std::memcmp(color, &zeros, sizeof(zeros)) == 0) {
        cleared.insert(image);
    }
    clear_color_image(cmdbuf, image, layout, color, num_ranges, ranges);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    const PFN_vkVoidFunction function = get_device_proc_addr(device, name);
    if (std::strcmp(name, "vkCreateImageView") == 0) {
        create_image_view = reinterpret_cast<PFN_vkCreateImageView>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateImageView);
    }
    if (std::strcmp(name, "vkCmdClearColorImage") == 0) {
        clear_color_image = reinterpret_cast<PFN_vkCmdClearColorImage>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CmdClearColorImage);
    }
    return function;
}

VKAPI_ATTR void VKAPI_CALL FeaturesWithoutNullDescriptor(VkPhysicalDevice physical,
                                                         VkPhysicalDeviceFeatures2* features) {
    get_features(physical, features);
    if (without_cube_arrays) {
        features->features.imageCubeArray = VK_FALSE;
    }
    for (auto* next = static_cast<VkBaseOutStructure*>(features->pNext); next; next = next->pNext) {
        if (with_broken_cubes &&
            next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES) {
            reinterpret_cast<VkPhysicalDeviceShaderFloat16Int8Features*>(next)->shaderFloat16 =
                VK_FALSE;
        }
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            reinterpret_cast<VkPhysicalDeviceRobustness2FeaturesEXT*>(next)->nullDescriptor =
                VK_FALSE;
        }
    }
}

/// AMD's driver without 16-bit floats is how the device knows GCN 4 and older, which have broken
/// cube images.
VKAPI_ATTR void VKAPI_CALL PropertiesOfAmd(VkPhysicalDevice physical,
                                           VkPhysicalDeviceProperties2* properties) {
    get_properties(physical, properties);
    for (auto* next = static_cast<VkBaseOutStructure*>(properties->pNext); next;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            reinterpret_cast<VkPhysicalDeviceDriverProperties*>(next)->driverID =
                VK_DRIVER_ID_AMD_PROPRIETARY;
        }
    }
}

struct TestDevice : VideoCore::Tests::VulkanTestDevice {
    explicit TestDevice(bool without_null_descriptor, bool cube_arrays, bool broken_cubes) {
        without_cube_arrays = !cube_arrays;
        with_broken_cubes = broken_cubes;
        views.clear();
        cleared.clear();
        const VkPhysicalDevice physical = device->GetPhysical();
        get_device_proc_addr = dld.vkGetDeviceProcAddr;
        changed.vkGetDeviceProcAddr = &GetDeviceProcAddr;
        if (without_null_descriptor) {
            get_features = dld.vkGetPhysicalDeviceFeatures2;
            changed.vkGetPhysicalDeviceFeatures2 = &FeaturesWithoutNullDescriptor;
        }
        if (broken_cubes) {
            get_properties = dld.vkGetPhysicalDeviceProperties2;
            changed.vkGetPhysicalDeviceProperties2 = &PropertiesOfAmd;
        }
        device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, changed), VK_NULL_HANDLE,
                       changed);
    }
    ~TestDevice() {
        device.reset();
    }
    Vulkan::vk::InstanceDispatch changed{dld};
};

// Made on the heap: Windows' main stack is 1 MiB.
struct Harness {
    explicit Harness(bool without_null_descriptor, bool cube_arrays = true,
                     bool broken_cubes = false)
        : test{without_null_descriptor, cube_arrays, broken_cubes} {}
    ~Harness() {
        // The placeholder's commands may not have run yet.
        scheduler.Finish();
    }

    std::array<u32, 4> Run(const Use& use, VkImageView image_view) {
        const auto& logical = test.device->GetLogical();
        const bool storage = use.access == Access::Read || use.access == Access::Write;
        const VkDescriptorType image_type =
            storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        const std::array bindings{
            VkDescriptorSetLayoutBinding{0, image_type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        const auto set_layout = logical.CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        const auto layout = logical.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1,
            .pSetLayouts = set_layout.address(),
        });
        const std::vector<u32> code = Program{use}.Assemble();
        const auto module = logical.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = code.size() * sizeof(u32),
            .pCode = code.data(),
        });
        const auto pipeline = logical.CreateComputePipeline({
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *module,
                .pName = "main",
            },
            .layout = *layout,
        });
        const std::array sizes{
            VkDescriptorPoolSize{image_type, 1},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
        };
        const auto pool = logical.CreateDescriptorPool({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
            .maxSets = 1,
            .poolSizeCount = static_cast<u32>(sizes.size()),
            .pPoolSizes = sizes.data(),
        });
        const auto sets = pool.Allocate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = *pool,
            .descriptorSetCount = 1,
            .pSetLayouts = set_layout.address(),
        });
        const auto sampler = logical.CreateSampler({
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        });
        const auto map = staging.Request(sizeof(std::array<u32, 4>), Vulkan::MemoryUsage::Download);
        std::memset(map.mapped_span.data(), 0xFF, sizeof(std::array<u32, 4>));
        const VkDescriptorImageInfo image_info{storage ? VK_NULL_HANDLE : *sampler, image_view,
                                               VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorBufferInfo buffer_info{map.buffer, map.offset,
                                                 sizeof(std::array<u32, 4>)};
        std::array<VkWriteDescriptorSet, 2> writes{};
        writes[0] = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = sets[0],
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = image_type,
            .pImageInfo = &image_info,
        };
        writes[1] = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = sets[0],
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffer_info,
        };
        logical.UpdateDescriptorSets(writes, {});
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([pipeline_handle = *pipeline, layout_handle = *layout,
                          set = sets[0]](Vulkan::vk::CommandBuffer cmdbuf) {
            static constexpr VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_handle);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, layout_handle, 0, set, {});
            cmdbuf.Dispatch(1, 1, 1);
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                   0, barrier);
        });
        scheduler.Finish();
        std::array<u32, 4> texel{};
        std::memcpy(texel.data(), map.mapped_span.data(), sizeof(texel));
        return texel;
    }

    TestDevice test;
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    Vulkan::StagingBufferPool staging{*test.device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{*test.device, scheduler};
    Vulkan::BlitImageHelper blit{*test.device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{*test.device};
    Vulkan::UpdateDescriptorQueue queue{*test.device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{*test.device, scheduler,     allocator,   staging,
                                        blit,         render_passes, descriptors, queue};
    Vulkan::ImageView null_view{runtime, VideoCommon::NullImageViewParams{}};
};

constexpr std::array<u32, 4> Zeros{};

/// Whether the emulator avoids cube images on this device. The placeholder has a 2D array's view
/// instead, which a shader that declares a cube can't read.
bool LacksCubeView(const Harness& harness, const Dimension& dimension) {
    return dimension.dim == spv::Dim::Cube &&
           harness.test.device->HasBrokenCubeImageCompatibility();
}

} // Anonymous namespace

TEST_CASE("An unbound texture reads as zeros whatever type the shader declares",
          "[video_core][vulkan][texture_cache][null_views]") {
    const bool broken_cubes = GENERATE(false, true);
    CAPTURE(broken_cubes);
    const auto harness = std::make_unique<Harness>(true, true, broken_cubes);
    REQUIRE_FALSE(harness->test.device->HasNullDescriptor());
    if (broken_cubes) {
        REQUIRE(harness->test.device->HasBrokenCubeImageCompatibility());
    }
    for (const Dimension& dimension : Dimensions) {
        if (dimension.type == TextureType::ColorArrayCube &&
            !harness->test.device->IsImageCubeArraySupported()) {
            continue;
        }
        INFO(dimension.name);
        const VkImageView view = harness->null_view.Handle(dimension.type);
        REQUIRE(view != VK_NULL_HANDLE);
        if (LacksCubeView(*harness, dimension)) {
            CHECK(views.at(view).viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
            CHECK(views.at(view).subresourceRange.layerCount == 1);
            continue;
        }
        CHECK(views.at(view).viewType == dimension.view_type);
        CHECK(harness->Run({Access::Sample, dimension}, view) == Zeros);
        CHECK(cleared.contains(views.at(view).image));
    }
}

TEST_CASE("Without cube arrays an unbound one gets no cube array's view",
          "[video_core][vulkan][texture_cache][null_views]") {
    const bool broken_cubes = GENERATE(false, true);
    CAPTURE(broken_cubes);
    const auto harness = std::make_unique<Harness>(true, false, broken_cubes);
    const VkImageView view = harness->null_view.Handle(TextureType::ColorArrayCube);
    REQUIRE(view != VK_NULL_HANDLE);
    const bool broken = harness->test.device->HasBrokenCubeImageCompatibility();
    if (broken_cubes) {
        REQUIRE(broken);
    }
    CHECK(views.at(view).viewType ==
          (broken ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE));
    for (const auto& [handle, info] : views) {
        CHECK(info.viewType != VK_IMAGE_VIEW_TYPE_CUBE_ARRAY);
    }
}

TEST_CASE("An unbound storage image reads as zeros in every format",
          "[video_core][vulkan][texture_cache][null_views]") {
    const auto harness = std::make_unique<Harness>(true);
    const auto& device = *harness->test.device;
    for (const StorageFormat& format : StorageFormats) {
        if (format.declared == spv::ImageFormat::Unknown &&
            !device.IsFormatlessImageLoadSupported()) {
            continue;
        }
        if (!device.IsFormatSupported(format.host, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                                      Vulkan::FormatType::Optimal)) {
            continue;
        }
        for (const Dimension& dimension : Dimensions) {
            if (!IsStorageType(dimension)) {
                continue;
            }
            INFO(format.name << ", " << dimension.name);
            const VkImageView view =
                harness->null_view.StorageView(dimension.type, format.format, false);
            REQUIRE(view != VK_NULL_HANDLE);
            CHECK(views.at(view).viewType == dimension.view_type);
            CHECK(views.at(view).format == format.host);
            const auto texel =
                harness->Run({Access::Read, dimension, format.scalar, format.declared}, view);
            // A format without alpha reads one there.
            CHECK((texel[0] | texel[1] | texel[2]) == 0);
            CHECK(cleared.contains(views.at(view).image));
        }
    }
}

TEST_CASE("A write to an unbound storage image doesn't reach unbound textures",
          "[video_core][vulkan][texture_cache][null_views]") {
    static constexpr u32 one = 0x3F800000; // 1.0f
    const auto harness = std::make_unique<Harness>(true);
    for (const Dimension& dimension : Dimensions) {
        if (!IsStorageType(dimension)) {
            continue;
        }
        INFO(dimension.name);
        const VkImageView view =
            harness->null_view.StorageView(dimension.type, ImageFormat::Typeless, false);
        harness->Run({Access::Write, dimension}, view);
        if (harness->test.device->IsFormatlessImageLoadSupported()) {
            CHECK(harness->Run({Access::Read, dimension}, view) ==
                  std::array<u32, 4>{one, one, one, one});
        }
        CHECK(harness->Run({Access::Sample, dimension},
                           harness->null_view.Handle(dimension.type)) == Zeros);
    }
}

TEST_CASE("With nullDescriptor an unbound texture has no view",
          "[video_core][vulkan][texture_cache][null_views]") {
    const auto harness = std::make_unique<Harness>(false);
    if (!harness->test.device->HasNullDescriptor()) {
        SKIP("The device has no nullDescriptor");
    }
    for (const Dimension& dimension : Dimensions) {
        INFO(dimension.name);
        CHECK(harness->null_view.Handle(dimension.type) == VK_NULL_HANDLE);
        CHECK(harness->null_view.StorageView(dimension.type, ImageFormat::Typeless, false) ==
              VK_NULL_HANDLE);
    }
}
