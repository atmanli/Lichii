// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace Core {
class System;
}

namespace FileSys {
class ManualContentProvider;
}

/// Boot steps the frontends share.
namespace FrontendCommon {

/// Loose RomFS folders keep thousands of files open through the VFS cache.
void RaiseOpenFileLimit();

/// Gives an initialized system the installed content and that of `provider`, which it keeps a
/// pointer to.
void SetUpContent(Core::System& system, FileSys::ManualContentProvider& provider);

/// Adds the content of the game at `path`, with the updates and DLC an archive brings, to
/// `provider`. Call it before System::Load: the game's control data (NACP) comes from there.
void AddGameContent(Core::System& system, FileSys::ManualContentProvider& provider,
                    const std::string& path);

} // namespace FrontendCommon
