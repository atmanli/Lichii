// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/// Boot steps the frontends share.
namespace FrontendCommon {

/// Loose RomFS folders keep thousands of files open through the VFS cache.
void RaiseOpenFileLimit();

} // namespace FrontendCommon
