// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdio>

#ifndef _WIN32
#include <sys/resource.h>
#endif

#include "core/core.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "frontend_common/boot.h"

namespace FrontendCommon {

void RaiseOpenFileLimit() {
#ifdef _WIN32
    // MSVCRT limits this to 2048 for some inexplicable (and likely arcane) reason,
    // so we have to account for that as well.
#ifdef __MSVCRT__
    _setmaxstdio(2048);
#else
    _setmaxstdio(8192);
#endif // __MSVCRT__
#else
    // Most sane systems should not hit the hard limit here.
    if (rlimit limit; getrlimit(RLIMIT_NOFILE, &limit) == 0) {
        limit.rlim_cur = std::min<rlim_t>(1048576, limit.rlim_max);
        setrlimit(RLIMIT_NOFILE, &limit);
    }
#endif // _WIN32
}

void SetUpContent(Core::System& system, FileSys::ManualContentProvider& provider) {
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*system.GetFilesystem());
}

void AddGameContent(Core::System& system, FileSys::ManualContentProvider& provider,
                    const std::string& path) {
    const auto file = system.GetFilesystem()->OpenFile(path, FileSys::OpenMode::Read);
    if (!file || provider.AddEntriesFromContainer(file)) {
        return;
    }
    const auto loader = Loader::GetLoader(system, file);
    if (u64 id{}; loader && loader->GetFileType() == Loader::FileType::NCA &&
                  loader->ReadProgramId(id) == Loader::ResultStatus::Success &&
                  FileSys::IsBaseApplicationTitleID(id)) {
        provider.AddEntry(FileSys::TitleType::Application,
                          FileSys::GetCRTypeFromNCAType(FileSys::NCA{file}.GetType()), id, file);
    }
}

} // namespace FrontendCommon
