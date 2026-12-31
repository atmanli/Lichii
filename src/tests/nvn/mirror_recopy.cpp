// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/settings.h"
#include "tests/nvn/ampere_exec.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/nvn/guest_memory.h"
#include "video_core/nvn/record.h"
#include "video_core/renderer_vulkan/nvn/nvn_context.h"
#include "video_core/renderer_vulkan/nvn/nvn_counters.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"

namespace {

using namespace std::chrono_literals;
namespace VC = VideoCommon::Nvn;

constexpr u64 SPLIT = u64{1} << 32;
constexpr u64 RESULT = u64{2} << 32;
/// As large as what any driver imports
constexpr u64 BLOCK = 64 * 1024;

/// Two pools: one whose two blocks aren't next to each other on the host, and one in one piece.
class SplitMemory final : public VC::GuestMemory {
public:
    explicit SplitMemory(bool tracked_) : tracked{tracked_}, raw(5 * BLOCK) {
        const auto address = reinterpret_cast<uintptr_t>(raw.data());
        host = raw.data() + (BLOCK - address % BLOCK) % BLOCK;
    }

    u8* Pointer(u64 va) override {
        if (va >= SPLIT && va < SPLIT + 2 * BLOCK) {
            return host + (va - SPLIT < BLOCK ? 0 : BLOCK) + (va - SPLIT);
        }
        return va >= RESULT && va < RESULT + BLOCK ? host + BLOCK + (va - RESULT) : nullptr;
    }
    u8* GetSpan(u64 va, size_t size) override {
        const bool across = va < SPLIT + BLOCK && va + size > SPLIT + BLOCK;
        return across || Pointer(va + size - 1) == nullptr ? nullptr : Pointer(va);
    }
    bool Read(u64 va, void* dst, size_t size) override {
        for (size_t i = 0; i < size; ++i) {
            const u8* const from = Pointer(va + i);
            if (from == nullptr) {
                return false;
            }
            static_cast<u8*>(dst)[i] = *from;
        }
        return true;
    }
    bool Write(u64 va, const void* src, size_t size) override {
        for (size_t i = 0; i < size; ++i) {
            u8* const to = Pointer(va + i);
            if (to == nullptr) {
                return false;
            }
            *to = static_cast<const u8*>(src)[i];
        }
        return true;
    }

    u64 Track(u64, u64) override {
        return tracked ? ++tracks : 0;
    }
    void TakeWritten(u64, u64 va, u64 size, std::vector<std::pair<u64, u64>>& runs) override {
        std::scoped_lock lock{mutex};
        std::erase_if(written, [&](const std::pair<u64, u64>& run) {
            const bool inside = run.first >= va && run.second <= va + size;
            if (inside) {
                runs.push_back(run);
            }
            return inside;
        });
    }
    void PeekWritten(u64, u64 va, u64 size, std::vector<std::pair<u64, u64>>& runs) override {
        std::scoped_lock lock{mutex};
        std::ranges::copy_if(written, std::back_inserter(runs), [&](const auto& run) {
            return run.first >= va && run.second <= va + size;
        });
    }

    u32 Word(u64 va) {
        u32 value;
        std::memcpy(&value, Pointer(va), sizeof(value));
        return value;
    }
    /// A write of the game
    void SetWord(u64 va, u32 value) {
        std::memcpy(Pointer(va), &value, sizeof(value));
        std::scoped_lock lock{mutex};
        written.emplace_back(va, va + sizeof(value));
    }

private:
    bool tracked;
    std::vector<u8> raw;
    u8* host{};
    std::mutex mutex;
    std::atomic<u64> tracks{0};
    std::vector<std::pair<u64, u64>> written;
};

struct ImportSettings {
    ImportSettings() {
        Settings::SetCurrentProgramIsSwitch2(true);
        Settings::SetNvnFallbackReason({});
        Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);
    }
    ~ImportSettings() {
        Settings::SetCurrentProgramIsSwitch2(switch2);
        Settings::SetNvnFallbackReason(fallback);
        Settings::values.graphics_path.SetValue(path);
    }
    decltype(Settings::CurrentProgramIsSwitch2()) switch2 = Settings::CurrentProgramIsSwitch2();
    decltype(Settings::GetNvnFallbackReason()) fallback = Settings::GetNvnFallbackReason();
    Settings::GraphicsPath path = Settings::values.graphics_path.GetValue();
};

/// Holds back what the queue is given after it, until it's opened.
class QueueGate {
public:
    explicit QueueGate(NvnTest::HeadlessVulkan& vulkan_) : vulkan{vulkan_} {
        REQUIRE(signal_semaphore != nullptr);
        const auto& logical = vulkan.device->GetLogical();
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
        std::scoped_lock lock{vulkan.submit_mutex};
        Vulkan::vk::Check(vulkan.device->GetGraphicsQueue().Submit(submit, *fence));
    }
    ~QueueGate() {
        Open();
        static_cast<void>(fence.Wait());
    }

    void Open() {
        if (std::exchange(open, true)) {
            return;
        }
        const VkSemaphoreSignalInfo signal{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
            .pNext = nullptr,
            .semaphore = *gate,
            .value = 1,
        };
        Vulkan::vk::Check(signal_semaphore(*vulkan.device->GetLogical(), &signal));
    }

private:
    /// The core function, or the extension's on a Vulkan 1.1 device.
    static PFN_vkSignalSemaphore SignalFunction(const Vulkan::Device& device) {
        const auto get = [&](const char* name) {
            return reinterpret_cast<PFN_vkSignalSemaphore>(
                device.GetDispatchLoader().vkGetDeviceProcAddr(*device.GetLogical(), name));
        };
        const auto core = get("vkSignalSemaphore");
        return core != nullptr ? core : get("vkSignalSemaphoreKHR");
    }

    NvnTest::HeadlessVulkan& vulkan;
    PFN_vkSignalSemaphore signal_semaphore{SignalFunction(*vulkan.device)};
    Vulkan::vk::Semaphore gate;
    Vulkan::vk::Fence fence;
    bool open{false};
};

/// The split pool's second block: a shader copies the word at NEW to its first one.
constexpr u64 TARGET = SPLIT + BLOCK;
constexpr u64 NEW = 0x40;
/// In the other pool, after the results
constexpr u64 SOURCE = 0x4000;

struct RecopyRig {
    /// Without imports each pool has a copy that the CPU fills.
    explicit RecopyRig(bool tracked, bool imports = true) : memory{tracked} {
        context = std::make_unique<Vulkan::Nvn::Context>(
            *vulkan.device, vulkan.submit_mutex, nullptr,
            Vulkan::Nvn::ContextOptions{
                .allow_host_import = imports,
                .background_backing = false,
                .on_queue_submit = [this] { ++queue_submits; },
            });
        context->SetGuestMemory(&memory);
        context->CreatePool({.serial = 1,
                             .guest_address = SPLIT,
                             .size = 2 * BLOCK,
                             .flags = Vulkan::Nvn::PoolFlag::CpuCached});
        context->CreatePool({.serial = 2,
                             .guest_address = RESULT,
                             .size = BLOCK,
                             .flags = Vulkan::Nvn::PoolFlag::CpuCached});
        const std::vector<AmpereExec::Inst> program{
            AmpereExec::MovC0(2, 0x20), AmpereExec::MovC0(3, 0x24), AmpereExec::Ldg(8, 2, NEW),
            AmpereExec::Stg(2, 0, 8),   AmpereExec::Exit,
        };
        context->CreateProgram(AmpereExec::Rig::MakeProgram(3, program));
    }

    /// The GPU writes the word at NEW to TARGET, in the guest's memory.
    void WriteOnGpu() {
        AmpereExec::PushRecord(list, VC::Op::BindProgram,
                               VC::BindProgramPayload{.program_serial = 3, .stages = 1u << 5});
        const VC::BufferRange range{TARGET, 0x100};
        AmpereExec::PushRecord(list, VC::Op::BindStorageBuffers,
                               VC::BindBuffersPayload{.stage = 5, .first = 0, .count = 1},
                               {reinterpret_cast<const u8*>(&range), sizeof(range)});
        AmpereExec::PushRecord(list, VC::Op::Dispatch, VC::DispatchPayload{.x = 1, .y = 1, .z = 1});
    }
    /// The GPU reads TARGET from the pool's copy in device memory.
    void ReadCopy(u32 result) {
        AmpereExec::PushRecord(list, VC::Op::CopyBufferToBuffer,
                               VC::CopyBufferToBufferPayload{
                                   .src = TARGET, .dst = RESULT + result * 0x100, .size = 0x20});
    }
    /// The GPU writes TARGET in the copy; the guest's memory gets it when the submission is over.
    void WriteToCopy() {
        AmpereExec::PushRecord(
            list, VC::Op::CopyBufferToBuffer,
            VC::CopyBufferToBufferPayload{.src = RESULT + SOURCE, .dst = TARGET, .size = 0x20});
    }
    /// The GPU writes a count of 0 to TARGET in the copy, and the CPU the time after it.
    void Report() {
        AmpereExec::PushRecord(
            list, VC::Op::ReportCounter,
            VC::ReportCounterPayload{.address = TARGET,
                                     .counter_type = Vulkan::Nvn::CounterType::SamplesPassed});
    }
    /// Returns once the queue has it.
    void Submit() {
        list.push_back(0);
        auto* const end = reinterpret_cast<VC::RecordHeader*>(&list.back());
        end->op = static_cast<u16>(VC::Op::End);
        end->size = 8;
        VC::Submission submission{};
        submission.seq = ++seq;
        submission.lists.push_back(std::exchange(list, {}));
        submission.retained_serials = {3};
        const u64 before = queue_submits;
        context->Submit(std::move(submission));
        const auto limit = std::chrono::steady_clock::now() + 20s;
        while (queue_submits == before && std::chrono::steady_clock::now() < limit) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(queue_submits > before);
    }
    u32 Result(u32 result) {
        return memory.Word(RESULT + result * 0x100);
    }

    ImportSettings settings;
    NvnTest::HeadlessVulkan vulkan;
    SplitMemory memory;
    std::atomic<u64> queue_submits{0};
    std::unique_ptr<Vulkan::Nvn::Context> context;
    std::vector<u64> list;
    u64 seq{};
};

} // Anonymous namespace

TEST_CASE("NVN mirror: a page copied after a GPU write takes the game's next bytes",
          "[nvn][mirror_recopy]") {
    const bool tracked = GENERATE(true, false);
    // The GPU's writes, each in a submission, before the game puts the first bytes back
    const u32 writes = GENERATE(1, 2);
    CAPTURE(tracked, writes);
    RecopyRig rig{tracked};
    rig.memory.SetWord(TARGET, 0xAAAA);
    rig.memory.SetWord(TARGET + NEW, 0xBBBB);

    rig.ReadCopy(0);
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    if (rig.context->Stats().pools_split_imported == 0) {
        SKIP("No split imports");
    }
    CHECK(rig.Result(0) == 0xAAAA);

    {
        QueueGate gate{rig.vulkan};
        for (u32 i = 0; i < writes; ++i) {
            rig.WriteOnGpu();
            rig.ReadCopy(1);
            rig.Submit();
        }
        // The write is still pending, so the CPU reads what was there before it.
        rig.ReadCopy(2);
        rig.Submit();
        REQUIRE_FALSE(rig.context->Wait(rig.seq - writes, 0ns));
        REQUIRE(rig.memory.Word(TARGET) == 0xAAAA);
        gate.Open();
        REQUIRE(rig.context->Wait(rig.seq, 20s));
    }
    REQUIRE(rig.memory.Word(TARGET) == 0xBBBB);
    CHECK(rig.Result(1) == 0xBBBB);
    CHECK(rig.Result(2) == 0xBBBB);

    rig.memory.SetWord(TARGET, 0xAAAA);
    rig.ReadCopy(3);
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    CHECK(rig.Result(3) == 0xAAAA);

    // Once the write is over, bytes that stay the same aren't copied again.
    const auto before = rig.context->Stats();
    rig.ReadCopy(4);
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    CHECK(rig.Result(4) == 0xAAAA);
    CHECK(rig.context->Stats().mirror_upload_bytes == before.mirror_upload_bytes);
    CHECK(rig.context->Stats().ops_failed == 0);
}

TEST_CASE("NVN mirror: a page partly written in the copy takes the game's next bytes",
          "[nvn][mirror_recopy]") {
    const bool tracked = GENERATE(true, false);
    const bool split = GENERATE(true, false);
    CAPTURE(tracked, split);
    RecopyRig rig{tracked, split};
    rig.memory.SetWord(TARGET, 0xAAAA);
    rig.memory.SetWord(RESULT + SOURCE, 0xBBBB);

    rig.ReadCopy(0);
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    if (split && rig.context->Stats().pools_split_imported == 0) {
        SKIP("No split imports");
    }
    CHECK(rig.Result(0) == 0xAAAA);

    rig.memory.SetWord(TARGET, 0xAAAA);
    {
        QueueGate gate{rig.vulkan};
        rig.WriteToCopy();
        rig.ReadCopy(1);
        rig.Submit();
        // This one takes the rest of the page from the game, and not what the GPU writes.
        rig.ReadCopy(2);
        rig.Submit();
        REQUIRE(rig.memory.Word(TARGET) == 0xAAAA);
        gate.Open();
        REQUIRE(rig.context->Wait(rig.seq, 20s));
    }
    REQUIRE(rig.memory.Word(TARGET) == 0xBBBB);
    CHECK(rig.Result(1) == 0xBBBB);
    CHECK(rig.Result(2) == 0xBBBB);

    rig.memory.SetWord(TARGET, 0xAAAA);
    rig.ReadCopy(3);
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    CHECK(rig.Result(3) == 0xAAAA);
    CHECK(rig.context->Stats().ops_failed == 0);
}

TEST_CASE("NVN mirror: a page with a counter's report takes the game's next bytes",
          "[nvn][mirror_recopy]") {
    const bool tracked = GENERATE(true, false);
    const bool split = GENERATE(true, false);
    CAPTURE(tracked, split);
    RecopyRig rig{tracked, split};
    const auto reset = [&] {
        for (u64 word = 0; word < 4; ++word) {
            rig.memory.SetWord(TARGET + word * 4, 0xAAAA);
        }
    };
    reset();
    rig.ReadCopy(0);
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    if (split && rig.context->Stats().pools_split_imported == 0) {
        SKIP("No split imports");
    }
    CHECK(rig.Result(0) == 0xAAAA);

    rig.Report();
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    REQUIRE(rig.memory.Word(TARGET) == 0);

    reset();
    rig.ReadCopy(1);
    rig.Submit();
    REQUIRE(rig.context->Wait(rig.seq, 20s));
    CHECK(rig.Result(1) == 0xAAAA);
    CHECK(rig.context->Stats().ops_failed == 0);
}
