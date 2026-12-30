// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "common/common_types.h"
#include "common/host_memory.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

struct VmaAllocator_T;
using VmaAllocator = VmaAllocator_T*;

namespace Vulkan {
class Device;
}

namespace Vulkan::Nvn {

class ImportRegistry;

constexpr VkBufferUsageFlags POOL_BUFFER_USAGE =
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;

constexpr VkBufferUsageFlags POOL_BUFFER_USAGE_ADDRESSABLE =
    POOL_BUFFER_USAGE | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

struct ImportedBuffer {
    ImportedBuffer() = default;
    ImportedBuffer(ImportedBuffer&&) = default;
    /// It would unmap the old view before the memory imported through it goes.
    ImportedBuffer& operator=(ImportedBuffer&&) = delete;

    Common::ImportView view; ///< First, so that it goes after that memory.
    vk::DeviceMemory memory;
    vk::Buffer buffer;
    VkDeviceSize size{};
};

/// Guest memory imported into the driver. The buffers bound in it share it, and it goes with the
/// last of them.
struct ImportedChunk {
    ImportedChunk() = default;
    ~ImportedChunk();
    ImportedChunk(ImportedChunk&&) = delete;
    ImportedChunk& operator=(ImportedChunk&&) = delete;

    Common::ImportView view; ///< First, so that it goes after that memory.
    vk::DeviceMemory memory;
    u8* host{};
    VkDeviceSize size{};
    u32 memory_type_bits{};
    u32 type_index{};
    bool window{}; ///< Made for all the pools in it, and kept until the context goes.
    u64 guest_base{};
    vk::Buffer address_buffer;
    u64 device_address{};
    Common::HostMemory* pin_memory{};
    const void* pin_host{};
    u64 pin_size{};
    std::shared_ptr<ImportRegistry> registry; ///< Where it is listed, if anywhere.
};

class HostImporter {
public:
    HostImporter(const Device& device, VmaAllocator allocator);

    [[nodiscard]] bool Available() const noexcept {
        return get_properties != nullptr;
    }

    [[nodiscard]] u64 Alignment() const noexcept {
        return min_alignment;
    }

    [[nodiscard]] bool IsAligned(const void* ptr, u64 size) const noexcept;

    /// Whether an import may undo what is written to its pages meanwhile. Then nothing may write
    /// there, neither the CPU (GuardImport) nor the GPU.
    [[nodiscard]] bool MayUndoWrites() const noexcept;

    /// backing: the guest memory that ptr is in, or null when it is in none.
    VkResult Import(void* ptr, VkDeviceSize size, Common::HostMemory* backing,
                    VkBufferUsageFlags usage, ImportedBuffer& out, std::string& error) const;

    [[nodiscard]] bool ProbeSharedMapping(VkBufferUsageFlags usage, std::string& error,
                                          VkResult& out_result) const;

    /// backing: the guest memory that ptr may be in, or null.
    static void MakeResident(const u8* ptr, VkDeviceSize size, const Common::HostMemory* backing);

    /// Maps the view to import [ptr, ptr + size) through and makes its pages resident there. With
    /// no view, does what MakeResident does. Every page has to be committed.
    [[nodiscard]] static Common::ImportView MapResident(const u8* ptr, VkDeviceSize size,
                                                        const Common::HostMemory* backing);

    struct ImportTiming {
        u64 resident_ns{};
        u64 props_ns{};
        u64 wait_ns{};
        u64 alloc_ns{};
    };

    /// Called when all but the driver's import is done. The lock is held until that is over. An
    /// empty one leaves the memory unimported.
    using ImportHold = std::function<std::unique_lock<std::mutex>()>;

    VkResult ImportChunk(u8* ptr, VkDeviceSize size, VkBufferUsageFlags usage, ImportedChunk& out,
                         std::string& error, ImportTiming* timing = nullptr,
                         const ImportHold& hold = {}) const;

    VkResult CreateBufferInChunk(const ImportedChunk& chunk, VkDeviceSize offset, VkDeviceSize size,
                                 VkBufferUsageFlags usage, vk::Buffer& out,
                                 std::string& error) const;

private:
    const Device& device;
    VmaAllocator allocator;
    PFN_vkGetMemoryHostPointerPropertiesEXT get_properties{};
    u64 min_alignment{};
};

}
