// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/service/hle_ipc.h"

namespace Core {
class System;
}

namespace Service::RO {

void LoopProcess(Core::System& system);

/// Handler factory for kaiHEN's "ldr:ro" replacement, served on its own manager before the
/// regular "ro" guest service starts (nx2-relink ports ask for it during their first instructions).
SessionRequestHandlerFactory MakeKaihenRoHandlerFactory(Core::System& system);

} // namespace Service::RO
