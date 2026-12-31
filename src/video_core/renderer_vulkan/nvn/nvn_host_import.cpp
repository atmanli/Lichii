// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <chrono>
#include <string_view>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <fmt/format.h>

#include "video_core/renderer_vulkan/nvn/nvn_host_import.h"
#include "video_core/renderer_vulkan/nvn/nvn_import_registry.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vma.h"

namespace Vulkan::Nvn {

namespace {

constexpr const char* UNCOMMITTED_ERROR =
    "part of the guest memory is not committed yet, import not tried";

/// Whether [ptr, ptr + size) is guest memory whose pages are all committed. Pages committed on a
/// host fault, which no kernel allocation or mapping covers, count as uncommitted too.
[[nodiscard]] bool IsCommitted(const Common::HostMemory& backing, const void* ptr,
                               VkDeviceSize size) {
    const auto offset = reinterpret_cast<uintptr_t>(ptr) -
                        reinterpret_cast<uintptr_t>(backing.BackingBasePointer());
    return offset <= backing.BackingSize() && size <= backing.BackingSize() - offset &&
           backing.UncommittedBytes(offset, size) == 0;
}

/// Whether the driver may undo what other threads write to the memory while it imports it. Only
/// NVIDIA's is known to. The others import without a guard if need be.
[[nodiscard]] bool NeedsGuard([[maybe_unused]] const Device& device) {
#ifdef _WIN32
    return device.GetDriverID() == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
#else
    return false;
#endif
}

/// Whether no import of the memory can be guarded, now or later, and the driver needs it.
[[nodiscard]] bool NeverGuarded(const Device& device, const Common::HostMemory* backing,
                                std::string& error) {
    if (backing == nullptr || !NeedsGuard(device)) {
        return false;
    }
    const std::string_view obstacle = backing->ImportGuardObstacle();
    if (obstacle.empty()) {
        return false;
    }
    error = fmt::format("the guest memory can't be protected during an import: {}", obstacle);
    return true;
}

/// Keeps other threads from writing to the guest memory while the driver imports it. Empty for
/// other memory, and off Windows. False, with the error, if there has to be one and there isn't.
[[nodiscard]] bool GuardImport([[maybe_unused]] const Device& device,
                               [[maybe_unused]] Common::HostMemory* backing,
                               [[maybe_unused]] const void* ptr, [[maybe_unused]] VkDeviceSize size,
                               [[maybe_unused]] const Common::ImportView& view,
                               [[maybe_unused]] Common::ImportGuard& guard,
                               [[maybe_unused]] std::string& error) {
#ifdef _WIN32
    if (backing != nullptr) {
        // Without a view the driver would get the read-only pages. NVIDIA's fails that import, and
        // every later one.
        std::string_view reason = "there is no view of it for the driver";
        if (view) {
            guard = backing->GuardImport(ptr, size, &reason);
        }
        if (!guard && NeedsGuard(device)) {
            error = fmt::format(
                "the guest memory can't be protected during the import, not tried: {}", reason);
            return false;
        }
    }
#endif
    return true;
}

constexpr VkDeviceSize PageSize = 4096;

void ReadPages(const u8* ptr, VkDeviceSize size) {
    for (const u8* page = ptr; page < ptr + size; page += PageSize) {
        static_cast<void>(*reinterpret_cast<const volatile u8*>(page));
    }
}

} // Anonymous namespace

ImportedChunk::~ImportedChunk() {
    address_buffer = {};
    memory = {};
    // Only now can its pages be imported again, or their memory given back.
    if (pin_memory != nullptr && pin_host != nullptr) {
        pin_memory->UnpinHostRange(pin_host, pin_size);
    }
    if (registry) {
        registry->Remove(this);
    }
}

void HostImporter::MakeResident(const u8* ptr, VkDeviceSize size,
                                const Common::HostMemory* backing) {
#ifdef _WIN32
    // The backing's own view can always be read, so its committed pages just are. For other
    // pages the kernel does the read: it fails on one without memory or access, and leaves a guard
    // page armed. VirtualQuery would tell them apart too, but it walks the whole region of equal
    // pages to size it.
    if (backing == nullptr || !IsCommitted(*backing, ptr, size)) {
        for (const u8* page = ptr; page < ptr + size; page += PageSize) {
            u8 byte;
            SIZE_T read;
            static_cast<void>(
                ReadProcessMemory(GetCurrentProcess(), page, &byte, sizeof(byte), &read));
        }
        return;
    }
#endif
    ReadPages(ptr, size);
}

Common::ImportView HostImporter::MapResident(const u8* ptr, VkDeviceSize size,
                                             const Common::HostMemory* backing) {
    Common::ImportView view = backing ? backing->MapImportView(ptr, size) : Common::ImportView{};
    if (view) {
        // Read through the view: the driver would probably take a fault for every page that is only
        // resident at another address. Nothing protects this view, and its pages stay committed.
        ReadPages(view.get(), size);
    } else {
        MakeResident(ptr, size, backing);
    }
    return view;
}

HostImporter::HostImporter(const Device& device_, VmaAllocator allocator_)
    : device{device_}, allocator{allocator_} {
    if (!device.IsExtExternalMemoryHostSupported()) {
        return;
    }
    const auto& dld = device.GetDispatchLoader();
    get_properties = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
        dld.vkGetDeviceProcAddr(*device.GetLogical(), "vkGetMemoryHostPointerPropertiesEXT"));
    if (!get_properties) {
        return;
    }
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_properties{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
        .pNext = nullptr,
        .minImportedHostPointerAlignment = 0,
    };
    VkPhysicalDeviceProperties2 properties2{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host_properties,
        .properties = {},
    };
    device.GetPhysical().GetProperties2(properties2);
    min_alignment = host_properties.minImportedHostPointerAlignment;
    if (min_alignment == 0 || !std::has_single_bit(min_alignment)) {
        get_properties = nullptr;
        min_alignment = 0;
    }
}

bool HostImporter::MayUndoWrites() const noexcept {
    return NeedsGuard(device);
}

bool HostImporter::IsAligned(const void* ptr, u64 size) const noexcept {
    if (!Available() || size == 0) {
        return false;
    }
    return reinterpret_cast<uintptr_t>(ptr) % min_alignment == 0 && size % min_alignment == 0;
}

VkResult HostImporter::Import(void* ptr, VkDeviceSize size, Common::HostMemory* backing,
                              VkBufferUsageFlags usage, ImportedBuffer& out,
                              std::string& error) const {
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!IsAligned(ptr, size)) {
        error = fmt::format("pointer {:p} / size {:#x} not aligned to {:#x}", static_cast<const void*>(ptr), size,
                            min_alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    // With this result the context asks for no more imports.
    if (NeverGuarded(device, backing, error)) {
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    // A failed import may not stay there: NVIDIA's driver on Windows then failed the later ones,
    // and allocations of host memory.
    if (backing && !IsCommitted(*backing, ptr, size)) {
        error = UNCOMMITTED_ERROR;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    Common::ImportView view = MapResident(static_cast<const u8*>(ptr), size, backing);
    const void* const guarded = ptr;
    if (view) {
        ptr = view.get();
    }

    VkMemoryHostPointerPropertiesEXT pointer_properties{
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    VkResult result = get_properties(
        logical, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &pointer_properties);
    if (result != VK_SUCCESS) {
        error = "vkGetMemoryHostPointerPropertiesEXT failed";
        return result;
    }

    const VkExternalMemoryBufferCreateInfo external_info{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_info,
        .flags = 0,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer raw_buffer{};
    result = dld.vkCreateBuffer(logical, &buffer_ci, nullptr, &raw_buffer);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer failed";
        return result;
    }
    vk::Buffer buffer{raw_buffer, logical, allocator, VK_NULL_HANDLE, {}, false, {}, dld};

    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(raw_buffer);
    const auto memory_properties = device.GetPhysical().GetMemoryProperties().memoryProperties;
    const u32 candidates = requirements.memoryTypeBits & pointer_properties.memoryTypeBits;
    u32 type_index = ~0u;
    for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
        if (!(candidates & (1u << i))) {
            continue;
        }
        const VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            type_index = i;
            break;
        }
    }
    if (type_index == ~0u) {
        error = fmt::format("no host-coherent memory type (host pointer types {:#x}, buffer types "
                            "{:#x})",
                            pointer_properties.memoryTypeBits, requirements.memoryTypeBits);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (requirements.size > size) {
        error = fmt::format("buffer needs {:#x} bytes, only {:#x} imported", requirements.size,
                            size);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    const VkMemoryAllocateFlagsInfo address_flags{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = nullptr,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
        .deviceMask = 0,
    };
    const VkImportMemoryHostPointerInfoEXT import_info{
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0 ? &address_flags : nullptr,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = ptr,
    };
    const VkMemoryAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import_info,
        .allocationSize = size,
        .memoryTypeIndex = type_index,
    };
    VkDeviceMemory raw_memory{};
    Common::ImportGuard guard;
    if (!GuardImport(device, backing, guarded, size, view, guard, error)) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    result = dld.vkAllocateMemory(logical, &allocate_info, nullptr, &raw_memory);
    guard.reset();
    if (result != VK_SUCCESS) {
        error = "vkAllocateMemory (import) failed";
        return result;
    }
    vk::DeviceMemory memory{raw_memory, logical, dld};
    result = dld.vkBindBufferMemory(logical, raw_buffer, raw_memory, 0);
    if (result != VK_SUCCESS) {
        error = "vkBindBufferMemory failed";
        return result;
    }
    out.buffer = std::move(buffer);
    out.memory = std::move(memory);
    out.view = std::move(view);
    out.size = size;
    return VK_SUCCESS;
}

VkResult HostImporter::ImportChunk(u8* ptr, VkDeviceSize size, VkBufferUsageFlags usage,
                                   ImportedChunk& out, std::string& error, ImportTiming* timing,
                                   const ImportHold& hold) const {
    using Clock = std::chrono::steady_clock;
    const auto ns_since = [](Clock::time_point begin) {
        return static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
    };
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!IsAligned(ptr, size)) {
        error = fmt::format("chunk {:p} / size {:#x} not aligned to {:#x}", static_cast<const void*>(ptr), size,
                            min_alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (NeverGuarded(device, out.pin_memory, error)) {
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    if (out.pin_memory && !IsCommitted(*out.pin_memory, ptr, size)) {
        error = UNCOMMITTED_ERROR;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    auto begin = Clock::now();
    Common::ImportView view = MapResident(ptr, size, out.pin_memory);
    u8* const import_ptr = view ? view.get() : ptr;
    if (timing) {
        timing->resident_ns = ns_since(begin);
    }
    VkMemoryHostPointerPropertiesEXT pointer_properties{
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    begin = Clock::now();
    VkResult result =
        get_properties(logical, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, import_ptr,
                       &pointer_properties);
    if (timing) {
        timing->props_ns = ns_since(begin);
    }
    if (result != VK_SUCCESS) {
        error = "vkGetMemoryHostPointerPropertiesEXT failed";
        return result;
    }
    const VkExternalMemoryBufferCreateInfo external_info{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const VkBufferCreateInfo probe_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_info,
        .flags = 0,
        .size = min_alignment,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer raw_probe{};
    result = dld.vkCreateBuffer(logical, &probe_ci, nullptr, &raw_probe);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer (probe) failed";
        return result;
    }
    vk::Buffer probe{raw_probe, logical, allocator, VK_NULL_HANDLE, {}, false, {}, dld};
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(raw_probe);
    const auto memory_properties = device.GetPhysical().GetMemoryProperties().memoryProperties;
    const u32 candidates = requirements.memoryTypeBits & pointer_properties.memoryTypeBits;
    u32 type_index = ~0u;
    for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((candidates & (1u << i)) && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            type_index = i;
            break;
        }
    }
    if (type_index == ~0u) {
        error = "no host-coherent memory type for the imported chunk";
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const VkMemoryAllocateFlagsInfo address_flags{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = nullptr,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
        .deviceMask = 0,
    };
    const VkImportMemoryHostPointerInfoEXT import_info{
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext =
            (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0 ? &address_flags : nullptr,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = import_ptr,
    };
    const VkMemoryAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import_info,
        .allocationSize = size,
        .memoryTypeIndex = type_index,
    };
    VkDeviceMemory raw_memory{};
    std::unique_lock<std::mutex> held;
    if (hold) {
        begin = Clock::now();
        held = hold();
        if (timing) {
            timing->wait_ns = ns_since(begin);
        }
        if (!held) {
            error = "the GPU wasn't idle in time";
            return VK_TIMEOUT;
        }
    }
    Common::ImportGuard guard;
    if (!GuardImport(device, out.pin_memory, ptr, size, view, guard, error)) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    begin = Clock::now();
    result = dld.vkAllocateMemory(logical, &allocate_info, nullptr, &raw_memory);
    if (timing) {
        timing->alloc_ns = ns_since(begin);
    }
    guard.reset();
    if (held) {
        held.unlock();
    }
    if (result != VK_SUCCESS) {
        error = "vkAllocateMemory (chunk import) failed";
        return result;
    }
    out.memory = vk::DeviceMemory{raw_memory, logical, dld};
    out.view = std::move(view);
    out.host = ptr;
    out.size = size;
    out.memory_type_bits = candidates;
    out.type_index = type_index;
    return VK_SUCCESS;
}

VkResult HostImporter::CreateBufferInChunk(const ImportedChunk& chunk, VkDeviceSize offset,
                                           VkDeviceSize size, VkBufferUsageFlags usage,
                                           vk::Buffer& out, std::string& error) const {
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    const VkExternalMemoryBufferCreateInfo external_info{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_info,
        .flags = 0,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer raw_buffer{};
    VkResult result = dld.vkCreateBuffer(logical, &buffer_ci, nullptr, &raw_buffer);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer failed";
        return result;
    }
    vk::Buffer buffer{raw_buffer, logical, allocator, VK_NULL_HANDLE, {}, false, {}, dld};
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(raw_buffer);
    if (!(requirements.memoryTypeBits & (1u << chunk.type_index)) || offset >= chunk.size ||
        (std::max)(size, requirements.size) > chunk.size - offset ||
        (requirements.alignment != 0 && offset % requirements.alignment != 0)) {
        error = fmt::format("pool at chunk offset {:#x} (+{:#x}) does not fit the chunk's memory "
                            "type/alignment {:#x}",
                            offset, size, requirements.alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    result = dld.vkBindBufferMemory(logical, raw_buffer, *chunk.memory, offset);
    if (result != VK_SUCCESS) {
        error = "vkBindBufferMemory (chunk) failed";
        return result;
    }
    out = std::move(buffer);
    return VK_SUCCESS;
}

bool HostImporter::ProbeSharedMapping(VkBufferUsageFlags usage, std::string& error,
                                      VkResult& out_result) const {
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        out_result = VK_ERROR_EXTENSION_NOT_PRESENT;
        return false;
    }
#if defined(__linux__) && defined(__NR_memfd_create)
#ifndef MFD_CLOEXEC
    constexpr unsigned int MFD_CLOEXEC = 0x0001U;
#endif
    const VkDeviceSize size = min_alignment;
    const long raw_fd = syscall(__NR_memfd_create, "nvn-import-probe", MFD_CLOEXEC);
    if (raw_fd < 0) {
        out_result = VK_SUCCESS;
        return true;
    }
    const int fd = static_cast<int>(raw_fd);
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        out_result = VK_SUCCESS;
        return true;
    }
    void* const ptr = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED,
                           fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        out_result = VK_SUCCESS;
        return true;
    }
    static_cast<volatile u8*>(ptr)[0] = 0;
    const VkResult result = [&] {
        ImportedBuffer probe_buf;
        return Import(ptr, size, nullptr, usage, probe_buf, error);
    }();
    munmap(ptr, static_cast<size_t>(size));
    close(fd);
    out_result = result;
    return result == VK_SUCCESS;
#else
    error.clear();
    out_result = VK_SUCCESS;
    return true;
#endif
}

}
