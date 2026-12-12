// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/host1x_test_process.h"
#include "video_core/cdma_pusher.h"
#include "video_core/host1x/host1x.h"

namespace CdmaPusherRegBoundsTest {

/// Exposes the register block so the test can see which writes landed.
class Pusher final : public Tegra::CDmaPusher {
public:
    explicit Pusher(Tegra::Host1x::Host1x& host1x_, std::promise<void>& done_)
        : CDmaPusher{host1x_, static_cast<s32>(Tegra::ChClassId::NvDec)}, done{done_} {}

    ~Pusher() override {
        StopThread();
    }

    const Tegra::ThiRegisters& Regs() const {
        return thi_regs;
    }

protected:
    void ProcessMethod(u32, u32) override {
        done.set_value();
    }

private:
    std::promise<void>& done;
};

constexpr u32 Immediate(u32 method, u32 value) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::Immediate) << 28) | (method << 16) | value;
}

constexpr u32 NonIncrementing(u32 method, u32 count) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::NonIncrementing) << 28) | (method << 16) |
           count;
}

} // namespace CdmaPusherRegBoundsTest

using namespace CdmaPusherRegBoundsTest;

TEST_CASE("A CDmaPusher drops guest writes to methods past its register block",
          "[video_core][cdma_pusher]") {
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);

    Tests::Host1xTestProcess process{system};
    auto& memory = process.Memory();
    u8* const backing = process.Page();

    // method_offset is the guest command word's 12-bit field, and mask and incrementing
    // sequences advance it further, so it reaches well past the 32-entry register block. A
    // write past it lands in the pusher's other members; the pusher must drop it.
    constexpr u32 NumRegs = static_cast<u32>(Tegra::ThiRegisters::NUM_REGS);
    const std::array<u32, 8> words{
        Immediate(static_cast<u32>(Tegra::ThiMethod::SetMethod0), 0x11223344), // in range: lands
        Immediate(NumRegs, 0xDEADBEEF),      // first out of range: dropped
        Immediate(0xFFF, 0xDEADBEEF),        // far out of range: dropped
        NonIncrementing(NumRegs - 1, 2),     // header: two values follow
        0xC0FFEE,                            // to the last register: lands
        0xBADBAD00,                          // one past it: dropped
        Immediate(static_cast<u32>(Tegra::ThiMethod::SetMethod1), 0xABCD), // completion marker
        Immediate(static_cast<u32>(Tegra::ThiMethod::SetMethod0), 0x55667788), // after the marker
    };
    std::memcpy(backing, words.data(), sizeof(words));

    std::promise<void> done;
    auto finished = done.get_future();
    auto pusher = std::make_unique<Pusher>(*host1x, done);
    pusher->PushEntries(
        Tegra::ChCommandHeaderList{memory, Tests::Host1xTestProcess::PageAddress, 7});

    if (finished.wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
        std::fputs("The CDmaPusher did not finish the command list in 5 s\n", stderr);
        std::abort();
    }

    const auto& regs = pusher->Regs();
    REQUIRE(regs.method_0 == 0x11223344);
    REQUIRE(regs.reg_array[NumRegs - 1] == 0xC0FFEE);
    // An out-of-range write must not have landed anywhere in the block.
    for (u32 i = 0; i < NumRegs; ++i) {
        REQUIRE(regs.reg_array[i] != 0xDEADBEEF);
        REQUIRE(regs.reg_array[i] != 0xBADBAD00);
    }
    // The pusher still runs after the dropped writes: destroying it exercises the members a
    // stray write would have corrupted.
    pusher.reset();
}
