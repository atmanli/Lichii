// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

#include "common/common_types.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_memory.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/engines/nv01_timer.h"
#include "video_core/dma_pusher.h"

namespace Core {
class System;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra {

class GPU;
class MemoryManager;

namespace Control {

struct ChannelState {
    explicit ChannelState(s32 bind_id);

    /// Gives the channel its address space, which it keeps from then on. Returns false, and
    /// changes nothing, if it has one already.
    bool BindAddressSpace(std::shared_ptr<MemoryManager> memory);

    void Init(Core::System& system, u64 program_id);

    /// Whether the channel's command streams are Switch 2's.
    bool UsesAmpere() const;

    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    struct Payload {
        explicit Payload(Core::System& system, MemoryManager& memory_manager, ChannelState& channel_state);

        /// 3D engine
        Engines::Maxwell3D maxwell_3d;
        /// 2D engine
        Engines::Fermi2D fermi_2d;
        /// Compute engine
        Engines::KeplerCompute kepler_compute;
        /// DMA engine
        Engines::MaxwellDMA maxwell_dma;
        /// Inline memory engine
        Engines::KeplerMemory kepler_memory;
        /// NV01 Timer
        Engines::Nv01Timer nv01_timer;
        DmaPusher dma_pusher;
    };
    /// Keeps memory_manager alive for the engines, which refer to it: so it goes after them.
    std::shared_ptr<MemoryManager> address_space;
    std::optional<Payload> payload;
    MemoryManager* memory_manager = nullptr;

    s32 bind_id = -1;
    u64 program_id = 0;
    /// The channel is a Switch 1 program's (a library applet over a Switch 2 application): Maxwell
    /// classes, macros and tiling, whatever the application uses.
    bool maxwell_process = false;
    bool initialized = false;
};

} // namespace Control

} // namespace Tegra
