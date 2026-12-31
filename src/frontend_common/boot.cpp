// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdio>

#ifndef _WIN32
#include <sys/resource.h>
#endif

#include "common/logging.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "frontend_common/boot.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

namespace FrontendCommon {

static void LoadDiskShaderCache(Core::System& system, u64 program_id, std::stop_token stop_loading,
                                const VideoCore::DiskResourceLoadCallback& progress) {
    system.GPU().ObtainContext();
    progress(VideoCore::LoadCallbackStage::Prepare, 0, 0);
    if (Settings::values.use_disk_shader_cache.GetValue()) {
        system.Renderer().ReadRasterizer()->LoadDiskResources(program_id, stop_loading, progress);
    }
    progress(VideoCore::LoadCallbackStage::Complete, 0, 0);
    system.GPU().ReleaseContext();
}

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

void StartLoadedGame(Core::System& system, std::stop_token stop_loading,
                     const VideoCore::DiskResourceLoadCallback& progress) {
    LoadDiskShaderCache(system, system.GetApplicationProcessProgramID(), stop_loading, progress);
    system.GPU().Start();

    // After a close during the shader cache load, the guest cores never start: starting them
    // then started the services just as they were closed, and a service left halfway (AM, with
    // its applet manager locked) blocked the next boot. Stopped, the core threads just leave.
    if (!stop_loading.stop_requested()) {
        system.GetCpuManager().OnGpuReady();
    }
}

bool ReloadDiskShaderCache(Core::System& system, u64 program_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& progress) {
    if (!Settings::values.use_disk_shader_cache.GetValue()) {
        return false;
    }
    LOG_INFO(Frontend, "Reloading disk shader cache for {:016X}", program_id);

    system.Pause();
    if (!system.GPU().WaitForIdle()) {
        return false;
    }
    LoadDiskShaderCache(system, program_id, stop_loading, progress);
    return true;
}

} // namespace FrontendCommon
