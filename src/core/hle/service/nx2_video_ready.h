// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <mutex>

#include "common/common_types.h"
#include "core/hle/kernel/k_event.h"

namespace Service {

struct Nx2VideoReadyState {
    void Signal(Kernel::KernelCore& kernel) {
        std::scoped_lock lk{mutex};
        if (event != nullptr && running && room.load(std::memory_order_relaxed)) {
            event->Signal(kernel);
        }
    }

    void SetRunning(Kernel::KernelCore& kernel, bool value) {
        std::scoped_lock lk{mutex};
        running = value;
        if (event != nullptr && !running) {
            event->Clear(kernel);
        }
    }

    bool IsRunning() {
        std::scoped_lock lk{mutex};
        return running;
    }

    /// The periodic re-signal (every TickInterval). Before the client has fed the decoder, it
    /// signals only every IdleTicksPerSignal ticks: Monster Hunter Stories 3's movie player
    /// (Unity on nn::codec) waits on this event with an 8 ms timeout and only marks its decoder
    /// thread started, which its dispatcher spins on before it asks for the first packet, once a
    /// wait times out. A 4 ms re-signal never let it time out, so its intro movie never started.
    void Tick(Kernel::KernelCore& kernel) {
        std::scoped_lock lk{mutex};
        if (!fed.load(std::memory_order_relaxed) && ++idle_ticks % IdleTicksPerSignal != 0) {
            return;
        }
        if (event != nullptr && running && room.load(std::memory_order_relaxed)) {
            event->Signal(kernel);
        }
    }

    static constexpr u32 IdleTicksPerSignal = 4; // 16 ms at a 4 ms tick, past an 8 ms timeout

    std::mutex mutex;
    Kernel::KEvent* event{};
    std::atomic<bool> room{true};
    /// The client has submitted input since the last configure, flush or stop.
    std::atomic<bool> fed{false};

private:
    bool running{true};
    u32 idle_ticks{};
};

} // namespace Service
