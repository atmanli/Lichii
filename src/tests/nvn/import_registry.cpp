// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"
#include "video_core/renderer_vulkan/nvn/nvn_import_registry.h"

namespace {

using namespace std::chrono_literals;
using Vulkan::Nvn::ImportedChunk;
using Vulkan::Nvn::ImportRegistry;
using Vulkan::Nvn::Pool;
using Impl = Vulkan::Nvn::Context::Impl;

u8* Host(uintptr_t address) {
    return reinterpret_cast<u8*>(address);
}

/// Guest memory in blocks as large as what the driver imports, each on any block of the host's.
class BlockMemory final : public VideoCommon::Nvn::GuestMemory {
public:
    BlockMemory(size_t block_, size_t count) : block{block_}, raw((count + 1) * block_) {
        const auto address = reinterpret_cast<uintptr_t>(raw.data());
        host = raw.data() + (block - address % block) % block;
    }

    void Map(u64 va, const std::vector<size_t>& blocks) {
        for (size_t i = 0; i < blocks.size(); ++i) {
            table[va + i * block] = host + blocks[i] * block;
        }
    }
    u8* Pointer(u64 va) override {
        const auto it = table.find(va - va % block);
        return it != table.end() ? it->second + va % block : nullptr;
    }
    u8* GetSpan(u64 va, size_t size) override {
        u8* const first = Pointer(va);
        for (u64 at = va - va % block; first != nullptr && at < va + size; at += block) {
            const u8* const pointer = Pointer((std::max)(at, va));
            if (pointer != first + ((std::max)(at, va) - va)) {
                return nullptr;
            }
        }
        return first;
    }
    bool Read(u64, void*, size_t) override {
        return false;
    }
    bool Write(u64, const void*, size_t) override {
        return false;
    }

    size_t block;
    u8* host{};

private:
    std::vector<u8> raw;
    std::map<u64, u8*> table;
};

/// A context that imports, as the direct NVN path makes it.
struct ImportRig {
    ImportRig() {
        Settings::SetCurrentProgramIsSwitch2(true);
        Settings::SetNvnFallbackReason({});
        Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);
        vulkan.emplace();
        impl = std::make_unique<Impl>(*vulkan->device, vulkan->submit_mutex, nullptr,
                                      Vulkan::Nvn::ContextOptions{.background_backing = false});
        if (!impl->HostImportEnabled()) {
            return;
        }
        memory.emplace((std::max)(u64{4096}, impl->importer->Alignment()), 32);
        for (size_t i = 0; i < 32; ++i) {
            std::memset(memory->host + i * memory->block, static_cast<int>(i + 1), memory->block);
        }
        impl->guest = &*memory;
    }

    std::shared_ptr<Pool> MakePool(const std::vector<size_t>& blocks) {
        const u64 va = next_va;
        next_va += u64{1} << 28;
        memory->Map(va, blocks);
        auto pool = std::make_shared<Pool>();
        pool->serial = va;
        pool->address = va;
        pool->size = blocks.size() * memory->block;
        pool->flags = Vulkan::Nvn::PoolFlag::CpuCached;
        pool->pending = true;
        return pool;
    }

    std::shared_ptr<Pool> Back(const std::vector<size_t>& blocks) {
        auto pool = MakePool(blocks);
        std::scoped_lock lock{impl->backing_mutex};
        impl->BackPoolLocked(*pool);
        return pool;
    }

    /// The first byte of each block, as the GPU reads it.
    std::vector<u8> GpuBlocks(VkBuffer buffer, u64 size) {
        Vulkan::vk::Buffer out = impl->CreateHostBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                        Vulkan::MemoryUsage::Download);
        impl->ImmediateSubmit([&](Vulkan::vk::CommandBuffer cmd) {
            cmd.CopyBuffer(buffer, *out, VkBufferCopy{0, 0, size});
        });
        out.Invalidate();
        std::vector<u8> bytes;
        for (u64 at = 0; at < size; at += memory->block) {
            bytes.push_back(out.Mapped()[at]);
        }
        return bytes;
    }

    struct SavedSettings {
        ~SavedSettings() {
            Settings::SetCurrentProgramIsSwitch2(switch2);
            Settings::SetNvnFallbackReason(fallback);
            Settings::values.graphics_path.SetValue(path);
        }
        decltype(Settings::CurrentProgramIsSwitch2()) switch2 = Settings::CurrentProgramIsSwitch2();
        decltype(Settings::GetNvnFallbackReason()) fallback = Settings::GetNvnFallbackReason();
        Settings::GraphicsPath path = Settings::values.graphics_path.GetValue();
    } saved;
    std::optional<NvnTest::HeadlessVulkan> vulkan;
    std::optional<BlockMemory> memory;
    std::unique_ptr<Impl> impl;
    u64 next_va{u64{1} << 32};
};

/// GPU work that ends when it's told to.
class GatedWork {
public:
    explicit GatedWork(ImportRig& rig_) : rig{rig_} {
        const auto& logical = rig.vulkan->device->GetLogical();
        const VkSemaphoreTypeCreateInfo type{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .pNext = nullptr,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue = 0,
        };
        gate = logical.CreateSemaphore({
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &type,
            .flags = 0,
        });
        fence = logical.CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
    }
    ~GatedWork() {
        if (submitted) {
            Open();
            static_cast<void>(fence.Wait());
        }
    }

    /// submit_mutex has to be taken.
    void Submit() {
        const u64 value = 1;
        const VkTimelineSemaphoreSubmitInfo timeline{
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .pNext = nullptr,
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &value,
            .signalSemaphoreValueCount = 0,
            .pSignalSemaphoreValues = nullptr,
        };
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const VkSubmitInfo submit{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = &timeline,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = gate.address(),
            .pWaitDstStageMask = &stage,
            .commandBufferCount = 0,
            .pCommandBuffers = nullptr,
            .signalSemaphoreCount = 0,
            .pSignalSemaphores = nullptr,
        };
        Vulkan::vk::Check(rig.vulkan->device->GetGraphicsQueue().Submit(submit, *fence));
        submitted = true;
    }
    void Open() {
        if (!std::exchange(open, true)) {
            const VkSemaphoreSignalInfo signal{
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                .pNext = nullptr,
                .semaphore = *gate,
                .value = 1,
            };
            const auto& device = *rig.vulkan->device;
            const auto get = [&](const char* name) {
                return reinterpret_cast<PFN_vkSignalSemaphore>(
                    device.GetDispatchLoader().vkGetDeviceProcAddr(*device.GetLogical(), name));
            };
            auto signal_semaphore = get("vkSignalSemaphore");
            if (signal_semaphore == nullptr) {
                // Vulkan 1.1 has it from the extension.
                signal_semaphore = get("vkSignalSemaphoreKHR");
            }
            Vulkan::vk::Check(signal_semaphore(*device.GetLogical(), &signal));
        }
    }
    bool Done() const {
        return fence.GetStatus() == VK_SUCCESS;
    }

private:
    ImportRig& rig;
    Vulkan::vk::Semaphore gate;
    Vulkan::vk::Fence fence;
    bool open{false};
    bool submitted{false};
};

/// Sees the driver's waits for fences and its imports of host memory.
class DriverCalls {
public:
    explicit DriverCalls(ImportRig& rig)
        : dispatch{
              const_cast<Vulkan::vk::DeviceDispatch&>(rig.vulkan->device->GetDispatchLoader())} {
        wait = dispatch.vkWaitForFences;
        allocate = dispatch.vkAllocateMemory;
        dispatch.vkWaitForFences = [](VkDevice device, u32 count, const VkFence* fences,
                                      VkBool32 all, u64 timeout) {
            if (on_wait) {
                on_wait();
            }
            return wait(device, count, fences, all, timeout);
        };
        dispatch.vkAllocateMemory = [](VkDevice device, const VkMemoryAllocateInfo* info,
                                       const VkAllocationCallbacks* callbacks,
                                       VkDeviceMemory* memory) {
            const auto* const next = static_cast<const VkBaseInStructure*>(info->pNext);
            if (on_import && next != nullptr &&
                next->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
                on_import();
            }
            return allocate(device, info, callbacks, memory);
        };
    }
    ~DriverCalls() {
        dispatch.vkWaitForFences = wait;
        dispatch.vkAllocateMemory = allocate;
        on_wait = {};
        on_import = {};
    }

    static inline std::function<void()> on_wait;
    static inline std::function<void()> on_import;

private:
    Vulkan::vk::DeviceDispatch& dispatch;
    static inline PFN_vkWaitForFences wait;
    static inline PFN_vkAllocateMemory allocate;
};

/// Whether another thread could take it.
bool IsFree(std::mutex& mutex) {
    return std::async(std::launch::async,
                      [&] {
                          const bool taken = mutex.try_lock();
                          if (taken) {
                              mutex.unlock();
                          }
                          return taken;
                      })
        .get();
}

} // Anonymous namespace

TEST_CASE("NVN import registry: a range is cut where imports begin and end",
          "[nvn][import_registry]") {
    ImportRegistry registry;
    const auto first = std::make_shared<ImportedChunk>();
    const auto second = std::make_shared<ImportedChunk>();
    registry.Add(first, Host(0x3000), 0x2000);
    registry.Add(second, Host(0x5000), 0x1000);

    const auto check =
        [&](uintptr_t begin, u64 size,
            const std::vector<std::tuple<uintptr_t, u64, const ImportedChunk*>>& expected) {
            CAPTURE(begin, size);
            const auto pieces = registry.Cut(Host(begin), size);
            REQUIRE(pieces.size() == expected.size());
            for (size_t i = 0; i < pieces.size(); ++i) {
                CAPTURE(i);
                const auto& [host, length, chunk] = expected[i];
                CHECK(pieces[i].host == Host(host));
                CHECK(pieces[i].size == length);
                CHECK(pieces[i].live.get() == chunk);
            }
        };
    check(0x1000, 0x2000, {{0x1000, 0x2000, nullptr}});
    check(0x3000, 0x2000, {{0x3000, 0x2000, first.get()}});
    check(0x4000, 0x1000, {{0x4000, 0x1000, first.get()}});
    check(0x6000, 0x1000, {{0x6000, 0x1000, nullptr}});
    check(0x2000, 0x5000,
          {{0x2000, 0x1000, nullptr},
           {0x3000, 0x2000, first.get()},
           {0x5000, 0x1000, second.get()},
           {0x6000, 0x1000, nullptr}});

    // A window grows up to the imports next to it.
    using Range = std::pair<uintptr_t, uintptr_t>;
    CHECK(registry.FreeAround(0x1000, 0x9000, 0x2000, 0x3000) == Range{0x1000, 0x3000});
    CHECK(registry.FreeAround(0x1000, 0x9000, 0x7000, 0x8000) == Range{0x6000, 0x9000});
    CHECK(registry.FreeAround(0x7000, 0x9000, 0x7000, 0x8000) == Range{0x7000, 0x9000});

    // A second import of some of the pages, from where the first begins
    const auto whole = std::make_shared<ImportedChunk>();
    registry.Add(whole, Host(0x3000), 0x8000, true);
    check(0x3000, 0x8000, {{0x3000, 0x8000, whole.get()}});
    check(0x5000, 0x3000, {{0x5000, 0x3000, whole.get()}});
    check(0x2000, 0xa000,
          {{0x2000, 0x1000, nullptr}, {0x3000, 0x8000, whole.get()}, {0xb000, 0x1000, nullptr}});
    CHECK(registry.FreeAround(0x1000, 0xf000, 0xc000, 0xd000) == Range{0xb000, 0xf000});
    CHECK(registry.FreeAround(0x1000, 0xf000, 0x1000, 0x2000) == Range{0x1000, 0x3000});

    // Each goes by itself, and leaves no page of the other free.
    registry.Remove(first.get());
    check(0x3000, 0x2000, {{0x3000, 0x2000, whole.get()}});
    registry.Remove(whole.get());
    check(0x2000, 0x4000, {{0x2000, 0x3000, nullptr}, {0x5000, 0x1000, second.get()}});
}

TEST_CASE("NVN import registry: pages the driver is still freeing are waited for",
          "[nvn][import_registry]") {
    ImportRegistry registry;
    auto chunk = std::make_shared<ImportedChunk>();
    const ImportedChunk* const key = chunk.get();
    registry.Add(chunk, Host(0x3000), 0x2000);
    // Nobody uses it any more, but it is still listed.
    chunk.reset();

    std::atomic<bool> done{false};
    std::vector<ImportRegistry::Piece> pieces;
    std::jthread other{[&] {
        pieces = registry.Cut(Host(0x4000), 0x2000);
        done = true;
    }};
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(done);
    // The pages around it are free all the time.
    CHECK(registry.Cut(Host(0x5000), 0x1000).size() == 1);
    registry.Remove(key);
    other.join();
    REQUIRE(pieces.size() == 1);
    CHECK(pieces[0].live == nullptr);
    CHECK(pieces[0].size == 0x2000);
}

TEST_CASE("NVN import registry: pages that a live import has aren't waited for",
          "[nvn][import_registry]") {
    ImportRegistry registry;
    auto going = std::make_shared<ImportedChunk>();
    const auto whole = std::make_shared<ImportedChunk>();
    registry.Add(going, Host(0x3000), 0x2000);
    registry.Add(whole, Host(0x2000), 0x4000, true);
    going.reset();
    const auto pieces = registry.Cut(Host(0x3000), 0x2000);
    REQUIRE(pieces.size() == 1);
    CHECK(pieces[0].live == whole);
}

TEST_CASE("NVN import registry: a pool uses the import that has all its pages",
          "[nvn][import_registry]") {
    ImportRig rig;
    if (!rig.memory) {
        SKIP("No host imports");
    }
    Impl& impl = *rig.impl;
    const u64 block = rig.memory->block;
    auto split = rig.Back({2, 3, 8, 9});
    REQUIRE(split->backing == Pool::Backing::Mirror);
    REQUIRE(split->split_runs.size() == 2);
    CHECK(impl.stats.split_runs_in_live_imports == 0);

    SECTION("a pool inside one of them uses it") {
        const auto pool = rig.Back({9});
        REQUIRE(pool->backing == Pool::Backing::Imported);
        CHECK(pool->chunk == split->split_runs[1].chunk);
        CHECK(impl.stats.pools_in_live_imports == 1);
        CHECK(rig.GpuBlocks(pool->Handle(), pool->size) == std::vector<u8>{10});
        // It stays for this pool when the one that made it goes.
        split.reset();
        rig.memory->host[9 * block] = 77;
        CHECK(rig.GpuBlocks(pool->Handle(), pool->size) == std::vector<u8>{77});
    }
    SECTION("one partly inside it is imported whole") {
        const auto pool = rig.Back({0, 1, 2, 3, 4, 5});
        REQUIRE(pool->backing == Pool::Backing::Imported);
        CHECK(pool->chunk != split->split_runs[0].chunk);
        CHECK(impl.stats.pools_overlap_whole == 1);
        CHECK(impl.stats.pools_overlap_split == 0);
        CHECK(impl.stats.overlap_waits == (impl.wait_to_overlap ? 1 : 0));
        CHECK(rig.GpuBlocks(pool->Handle(), pool->size) == std::vector<u8>{1, 2, 3, 4, 5, 6});

        // What the GPU writes through one import is there in the other and for the CPU.
        const auto fill = [&](VkBuffer buffer, u64 offset, u32 value) {
            impl.ImmediateSubmit([&](Vulkan::vk::CommandBuffer cmd) {
                cmd.FillBuffer(buffer, offset, block, value);
            });
        };
        fill(pool->Handle(), 2 * block, 0x51515151);
        fill(*split->split_runs[0].imported.buffer, block, 0x52525252);
        CHECK(rig.GpuBlocks(*split->split_runs[0].imported.buffer, 2 * block) ==
              std::vector<u8>{0x51, 0x52});
        CHECK(rig.GpuBlocks(pool->Handle(), pool->size) == std::vector<u8>{1, 2, 0x51, 0x52, 5, 6});
        CHECK(rig.memory->host[2 * block] == 0x51);
        CHECK(rig.memory->host[3 * block] == 0x52);

        // Later pools use it, also once the smaller import has gone.
        split.reset();
        const auto later = rig.Back({2, 3, 4});
        CHECK(later->chunk == pool->chunk);
    }
    SECTION("a pool with the same pages twice imports them once") {
        const auto pool = rig.Back({12, 13, 12});
        REQUIRE(pool->split_runs.size() == 2);
        CHECK(pool->split_runs[0].size == 2 * block);
        CHECK(pool->split_runs[1].chunk == pool->split_runs[0].chunk);
        CHECK(rig.GpuBlocks(*pool->split_runs[1].imported.buffer, block) == std::vector<u8>{13});
    }
    SECTION("a window ends at them") {
        const u64 va = u64{1} << 40;
        rig.memory->Map(va, {0, 1, 2, 3, 4});
        const auto found = impl.ImportWindow(va, block, rig.memory->host);
        REQUIRE(found);
        CHECK(found->host == rig.memory->host);
        CHECK(found->size == 2 * block);
    }
    SECTION("its pages are free once its last user goes") {
        split.reset();
        const auto pieces = impl.import_registry->Cut(rig.memory->host, 32 * block);
        REQUIRE(pieces.size() == 1);
        CHECK(pieces[0].live == nullptr);
        const auto pool = rig.Back({0, 1, 2, 3, 4, 5});
        CHECK(pool->backing == Pool::Backing::Imported);
        CHECK(impl.stats.pools_overlap_whole == 0);
    }
}

TEST_CASE("NVN import registry: a second import of pages waits for the GPU",
          "[nvn][import_registry]") {
    ImportRig rig;
    if (!rig.memory) {
        SKIP("No host imports");
    }
    Impl& impl = *rig.impl;
    // On any driver
    impl.wait_to_overlap = true;
    impl.overlap_wait_limit = 60s;
    const u64 block = rig.memory->block;
    const auto first = rig.Back({2, 3, 8, 9});
    REQUIRE(first->split_runs.size() == 2);
    std::mutex& submit_mutex = rig.vulkan->submit_mutex;
    const auto submit = [&](GatedWork& work) {
        std::scoped_lock lock{submit_mutex};
        work.Submit();
    };
    DriverCalls calls{rig};
    u32 waits = 0;
    u32 imports = 0;

    SECTION("for what was submitted before, and for what others submit while it waits") {
        GatedWork before{rig};
        GatedWork meanwhile{rig};
        submit(before);
        calls.on_wait = [&] {
            if (++waits == 1) {
                CHECK_FALSE(before.Done());
                CHECK(IsFree(submit_mutex));
                submit(meanwhile);
                before.Open();
            } else {
                CHECK_FALSE(meanwhile.Done());
                CHECK_FALSE(IsFree(submit_mutex));
                meanwhile.Open();
            }
        };
        calls.on_import = [&] {
            ++imports;
            CHECK(before.Done());
            CHECK(meanwhile.Done());
            // Nothing can be submitted until it's over.
            CHECK_FALSE(IsFree(submit_mutex));
        };
        const auto pool = rig.Back({0, 1, 2});
        calls.on_wait = {};
        CHECK(waits == 2);
        CHECK(imports == 1);
        CHECK(IsFree(submit_mutex));
        CHECK(pool->backing == Pool::Backing::Imported);
        CHECK(impl.stats.overlap_waits == 1);
        CHECK(impl.stats.overlap_wait_timeouts == 0);
    }
    SECTION("only if the rest of the import is ready") {
        calls.on_wait = [&] { ++waits; };
        const auto pool = rig.MakePool({0, 1, 2});
        VkResult result{};
        std::string error;
        // Half a block isn't aligned.
        Pool half;
        half.size = block / 2;
        CHECK(impl.ImportOverlapping(half, pool->host = rig.memory->host, result, error) ==
              nullptr);
        CHECK(result != VK_SUCCESS);
        CHECK(waits == 0);
    }
    SECTION("but not for ever: then the pool is split") {
        impl.overlap_wait_limit = 1ms;
        GatedWork work{rig};
        submit(work);
        const auto pool = rig.Back({0, 1, 2, 3, 4, 5});
        CHECK_FALSE(work.Done());
        REQUIRE(pool->backing == Pool::Backing::Mirror);
        CHECK(pool->host == nullptr);
        CHECK(impl.stats.overlap_wait_timeouts == 1);
        CHECK(impl.stats.pools_overlap_split == 1);
        CHECK(impl.stats.host_import_failures == 0);
        CHECK(impl.unfinished_waits.size() == 1);
        CHECK(IsFree(submit_mutex));

        // While that work goes on, the next ones don't wait at all.
        calls.on_wait = [&] { ++waits; };
        CHECK(rig.Back({9, 10})->backing == Pool::Backing::Mirror);
        CHECK(waits == 0);
        CHECK(impl.stats.overlap_wait_timeouts == 2);
        CHECK(impl.unfinished_waits.size() == 1);
        calls.on_wait = {};

        impl.overlap_wait_limit = 60s;
        work.Open();
        REQUIRE(pool->split_runs.size() == 3);
        CHECK(pool->split_runs[1].chunk == first->split_runs[0].chunk);
        CHECK(impl.stats.split_runs_in_live_imports == 2);
        std::vector<u8> seen;
        u64 end = 0;
        for (const Pool::SplitRun& run : pool->split_runs) {
            CHECK(run.offset == end);
            end += run.size;
            const auto bytes = rig.GpuBlocks(*run.imported.buffer, run.size);
            seen.insert(seen.end(), bytes.begin(), bytes.end());
        }
        CHECK(end == pool->size);
        CHECK(seen == std::vector<u8>{1, 2, 3, 4, 5, 6});

        SECTION("the next one is imported whole again") {
            CHECK(rig.Back({7, 8})->backing == Pool::Backing::Imported);
            CHECK(impl.unfinished_waits.empty());
        }
        SECTION("without split imports it gets a copy") {
            impl.raw_split_import = false;
            impl.overlap_wait_limit = 1ms;
            GatedWork more{rig};
            submit(more);
            const auto copy = rig.Back({7, 8});
            CHECK(copy->backing == Pool::Backing::Mirror);
            CHECK(copy->split_runs.empty());
            CHECK(copy->host == rig.memory->host + 7 * block);
            CHECK(impl.stats.pools_overlap_mirrored == 1);
            CHECK(impl.stats.host_import_failures == 0);
        }
    }
}

TEST_CASE("NVN import registry: a partly imported pool is left to the replay thread",
          "[nvn][import_registry]") {
    ImportRig rig;
    if (!rig.memory) {
        SKIP("No host imports");
    }
    Impl& impl = *rig.impl;
    const auto first = rig.Back({2, 3, 8, 9});
    REQUIRE(first->split_runs.size() == 2);
    const auto partly = rig.MakePool({0, 1, 2});
    const auto apart = rig.MakePool({20, 21});
    {
        std::scoped_lock lock{impl.backing_queue_mutex};
        impl.backing_queue.push_back(partly);
        impl.backing_queue.push_back(apart);
    }
    std::jthread background{[&] { impl.BackingMain(); }};
    for (int i = 0; i < 500 && apart->pending; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    {
        std::scoped_lock lock{impl.backing_queue_mutex};
        impl.backing_stop = true;
    }
    impl.backing_cv.notify_all();
    background.join();
    REQUIRE_FALSE(apart->pending);
    CHECK(apart->backing == Pool::Backing::Imported);
    CHECK(partly->pending);
    CHECK(impl.stats.overlap_waits == 0);

    impl.EnsureBacking(*partly);
    CHECK_FALSE(partly->pending);
    CHECK(partly->backing == Pool::Backing::Imported);
    CHECK(impl.stats.pools_overlap_whole == 1);
}
