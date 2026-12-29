// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <qdebug.h>
#include "common/nx2_activity.h"
#include "core/core.h"
#include "emu_thread.h"
#include "frontend_common/boot.h"
#include "qt_common/qt_common.h"
#include "video_core/rasterizer_interface.h"

namespace {

void NoteLoadStage(VideoCore::LoadCallbackStage stage, std::size_t value, std::size_t total) {
    const char* const name = [stage] {
        switch (stage) {
        case VideoCore::LoadCallbackStage::Prepare:
            return "preparing the shader cache";
        case VideoCore::LoadCallbackStage::Build:
            return "building cached shaders";
        case VideoCore::LoadCallbackStage::Complete:
            return "shader cache loaded";
        case VideoCore::LoadCallbackStage::Warm:
            return "precaching shaders";
        }
        return "";
    }();
    Common::Nx2Activity::NoteLoadStage(name, value, total);
}

} // Anonymous namespace

EmuThread::EmuThread() {}

EmuThread::~EmuThread() = default;

void EmuThread::run() {
    Common::SetCurrentThreadName("EmuControlThread");

    auto stop_token = m_stop_source.get_token();

    QtCommon::system->RegisterHostThread();

    FrontendCommon::StartLoadedGame(
        *QtCommon::system, stop_token,
        [this](VideoCore::LoadCallbackStage stage, std::size_t value, std::size_t total) {
            NoteLoadStage(stage, value, total);
            emit LoadProgress(stage, value, total);
        });

    if (QtCommon::system->DebuggerEnabled()) {
        QtCommon::system->InitializeDebugger();
    }

    while (!stop_token.stop_requested()) {
        std::unique_lock lk{m_should_run_mutex};
        if (m_should_run) {
            Common::Nx2Activity::SetPhase(Common::Nx2Activity::Phase::Running);
            Common::Nx2Activity::AddEvent("The game runs");
            QtCommon::system->Run();
            m_stopped.Reset();

            m_should_run_cv.wait(lk, stop_token, [&] {
                return !m_should_run || m_pending_shader_cache_title.has_value();
            });

            if (m_should_run && m_pending_shader_cache_title.has_value()) {
                const u64 program_id = *m_pending_shader_cache_title;
                m_pending_shader_cache_title.reset();

                lk.unlock();
                this->ReloadDiskShaderCache(program_id);
                lk.lock();
            }
        } else {
            Common::Nx2Activity::SetPhase(Common::Nx2Activity::Phase::Paused);
            QtCommon::system->Pause();
            Common::Nx2Activity::AddEvent("The game is paused");
            m_stopped.Set();

            EmulationPaused(lk);
            m_should_run_cv.wait(lk, stop_token, [&] { return m_should_run; });
            EmulationResumed(lk);
        }
    }

    Common::Nx2Activity::SetPhase(Common::Nx2Activity::Phase::None);
    Common::Nx2Activity::AddEvent("The game stops");
    // Shutdown the main emulated process
    QtCommon::system->DetachDebugger();
    QtCommon::system->ShutdownMainProcess();
}

void EmuThread::ReloadDiskShaderCache(u64 program_id) {
    FrontendCommon::ReloadDiskShaderCache(
        *QtCommon::system, program_id, m_stop_source.get_token(),
        [this](VideoCore::LoadCallbackStage stage, std::size_t value, std::size_t total) {
            if (stage == VideoCore::LoadCallbackStage::Prepare) {
                emit ShaderCacheReloadStarted();
            }
            NoteLoadStage(stage, value, total);
            emit LoadProgress(stage, value, total);
            if (stage == VideoCore::LoadCallbackStage::Complete) {
                emit ShaderCacheReloadFinished();
            }
        });
}

// Unlock while emitting signals so that the main thread can
// continue pumping events.

void EmuThread::EmulationPaused(std::unique_lock<std::mutex>& lk) {
    lk.unlock();
    emit DebugModeEntered();
    lk.lock();
}

void EmuThread::EmulationResumed(std::unique_lock<std::mutex>& lk) {
    lk.unlock();
    emit DebugModeLeft();
    lk.lock();
}
