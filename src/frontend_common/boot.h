// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stop_token>
#include <string>

#include "video_core/rasterizer_interface.h"

namespace Core {
class System;
}

namespace FileSys {
class ManualContentProvider;
}

/// Boot steps the frontends share.
namespace FrontendCommon {

inline void IgnoreProgress(VideoCore::LoadCallbackStage, std::size_t, std::size_t) {}

/// Loose RomFS folders keep thousands of files open through the VFS cache.
void RaiseOpenFileLimit();

/// Gives an initialized system the installed content and that of `provider`, which it keeps a
/// pointer to.
void SetUpContent(Core::System& system, FileSys::ManualContentProvider& provider);

/// Adds the content of the game at `path`, with the updates and DLC an archive brings, to
/// `provider`. Call it before System::Load: the game's control data (NACP) comes from there.
void AddGameContent(Core::System& system, FileSys::ManualContentProvider& provider,
                    const std::string& path);

/// Loads the disk shader cache of a loaded game, then starts the GPU and, unless loading was
/// stopped, the CPU. `progress` also gets the Prepare and Complete stages.
void StartLoadedGame(Core::System& system, std::stop_token stop_loading = {},
                     const VideoCore::DiskResourceLoadCallback& progress = IgnoreProgress);

/// Loads another program's disk shader cache, for a running game that changed programs. Returns
/// whether it did; the system is then paused.
bool ReloadDiskShaderCache(Core::System& system, u64 program_id, std::stop_token stop_loading = {},
                           const VideoCore::DiskResourceLoadCallback& progress = IgnoreProgress);

} // namespace FrontendCommon
