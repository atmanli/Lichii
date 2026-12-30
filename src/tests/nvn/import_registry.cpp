// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <thread>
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

    std::shared_ptr<Pool> Back(const std::vector<size_t>& blocks) {
        const u64 va = next_va;
        next_va += u64{1} << 28;
        memory->Map(va, blocks);
        auto pool = std::make_shared<Pool>();
        pool->serial = va;
        pool->address = va;
        pool->size = blocks.size() * memory->block;
        pool->flags = Vulkan::Nvn::PoolFlag::CpuCached;
        pool->pending = true;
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

    registry.Remove(Host(0x3000));
    check(0x2000, 0x4000, {{0x2000, 0x3000, nullptr}, {0x5000, 0x1000, second.get()}});
}

TEST_CASE("NVN import registry: pages the driver is still freeing are waited for",
          "[nvn][import_registry]") {
    ImportRegistry registry;
    auto chunk = std::make_shared<ImportedChunk>();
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
    registry.Remove(Host(0x3000));
    other.join();
    REQUIRE(pieces.size() == 1);
    CHECK(pieces[0].live == nullptr);
    CHECK(pieces[0].size == 0x2000);
}

TEST_CASE("NVN import registry: no pool imports pages that another import has",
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
    SECTION("a pool partly inside one of them is split") {
        const auto pool = rig.Back({0, 1, 2, 3, 4, 5});
        REQUIRE(pool->backing == Pool::Backing::Mirror);
        CHECK(pool->host == nullptr);
        REQUIRE(pool->split_runs.size() == 3);
        CHECK(pool->split_runs[1].chunk == split->split_runs[0].chunk);
        CHECK(impl.stats.pools_overlap_split == 1);
        CHECK(impl.stats.split_runs_in_live_imports == 1);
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
    }
    SECTION("without split imports it gets a copy") {
        impl.raw_split_import = false;
        const auto pool = rig.Back({1, 2});
        CHECK(pool->backing == Pool::Backing::Mirror);
        CHECK(pool->split_runs.empty());
        CHECK(pool->host == rig.memory->host + block);
        CHECK(impl.stats.pools_overlap_mirrored == 1);
        CHECK(impl.stats.host_import_failures == 0);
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
    }
}
