// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__OPENORBIS__)
#include <signal.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/debugger/nx2_session_use.h"
#include "core/device_memory.h"
#include "core/hle/kernel/global_scheduler_context.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/caps/caps_manager.h"
#include "core/hle/service/caps/caps_su.h"
#include "core/hle/service/glue/time/static.h"
#include "core/hle/service/nx2_gsv.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "tests/common/host_memory_test_access.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/test_log.h"
#include "tests/core/sleeping_nro.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

using Tests::HeadlessWindow;
using Tests::SleepingNro;

namespace {

/// Reaches a private member without changing its class: access isn't checked in an explicit
/// instantiation.
template <auto Member, typename Tag>
struct PrivateMember {
    friend constexpr auto Get(Tag) {
        return Member;
    }
};
struct LimitLock {
    friend constexpr auto Get(LimitLock);
};
template struct PrivateMember<&Kernel::KResourceLimit::m_lock, LimitLock>;
struct LockTag {
    friend constexpr auto Get(LockTag);
};
template struct PrivateMember<&Kernel::KLightLock::m_tag, LockTag>;

template <typename Condition>
bool WaitUntil(std::chrono::milliseconds limit, Condition&& condition) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= end) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

/// Boots a game and runs `run` in a service's thread on the guest core. It starts `host_threads`
/// host threads, calls the function it gets, and after `stop` ends them and waits for them. Closing
/// them takes the resource limit's lock. Another thread of the same core holds it until then, and
/// needs that core to give it back: a join that waits for the lock never ends.
/// `stop_from_host` is for a `run` that something else has to end.
void CheckHostThreadsEnd(
    bool multi_core, s32 host_threads,
    std::function<void(Core::System&, const std::function<void()>&, const std::atomic<bool>&)> run,
    std::function<void()> stop_from_host = {}) {
    using namespace std::chrono_literals;
    ScopedSystemTestContext environment;
    const bool previous_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(previous_multi_core);
    };
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.use_multi_core.SetValue(multi_core);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    auto& kernel = system.Kernel();
    Kernel::KLightLock& lock = kernel.GetSystemResourceLimit()->*Get(LimitLock{});
    std::atomic<Kernel::KThread*> service{};
    std::atomic<Kernel::KThread*> holder{};
    std::atomic<bool> stop{};
    std::atomic<bool> service_ended{};
    std::atomic<bool> release{};
    std::atomic<bool> given_back{};
    std::atomic<bool> holder_ended{};
    kernel.RunOnGuestCoreProcess("service", [&] {
        // Too late if the boot took longer than the test waits.
        if (!stop) {
            run(system, [&] { service = Kernel::GetCurrentThreadPointer(kernel); }, stop);
        }
        service_ended = true;
    });
    kernel.RunOnGuestCoreProcess("holder", [&] {
        while (!service && !stop) {
            Kernel::Svc::SleepThread(system, 1'000'000);
        }
        if (service) {
            lock.Lock();
            holder = Kernel::GetCurrentThreadPointer(kernel);
            while (!release) {
                Kernel::Svc::SleepThread(system, 1'000'000);
            }
            if (!given_back.exchange(true)) {
                lock.Unlock();
            }
        }
        holder_ended = true;
    });
    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();

    const bool held = WaitUntil(60s, [&] { return holder.load() != nullptr; });
    // The service's own host threads.
    auto* const process = service ? service.load()->GetOwnerProcess() : nullptr;
    const auto listed_host_threads = [&] {
        Kernel::KScopedLightLock ll{process->GetListLock()};
        s32 count = 0;
        for (const Kernel::KThread& thread : process->GetThreadList()) {
            count += thread.IsDummyThread();
        }
        return count;
    };
    const s32 started = held ? listed_host_threads() : 0;
    // One of them has left the process's list, and something waits for the lock.
    const auto exit_waits = [&] {
        if (listed_host_threads() >= started) {
            return false;
        }
        Kernel::KScopedSchedulerLock sl{kernel};
        return holder.load()->GetNumKernelWaiters() != 0;
    };
    stop = true;
    std::thread stopper;
    if (stop_from_host && service) {
        stopper = std::thread{[&] {
            kernel.RegisterHostThread();
            stop_from_host();
        }};
    }
    bool waited = false;
    if (held) {
        waited = WaitUntil(20s, exit_waits);
        // Time for the service to reach its wait for them. With less, a join that waits for the
        // lock could pass, but one that doesn't can't fail.
        std::this_thread::sleep_for(200ms);
    }
    release = true;
    const bool ended = WaitUntil(10s, [&] { return service_ended && holder_ended; });
    if (held && !given_back.exchange(true)) {
        // The holder has no core to do it on.
        lock.UnlockSlowPath(reinterpret_cast<uintptr_t>(holder.load()));
    }
    if (stopper.joinable()) {
        stopper.join();
    }
    if (!WaitUntil(10s, [&] { return service_ended && holder_ended; })) {
        // The system can't be destroyed under the service.
        std::fprintf(stderr, "The service or the holder of the lock never ended\n");
        std::_Exit(EXIT_FAILURE);
    }
    system.ShutdownMainProcess();

    REQUIRE(held);
    REQUIRE(started == host_threads);
    REQUIRE(waited);
    CHECK(ended);
}

} // namespace

namespace {

/// Runs `service` on a guest core next to a sleeping game, which is stopped after 200 ms.
void RunNextToGame(bool multicore, std::function<void(Core::System&)> service) {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.use_multi_core.SetValue(multicore);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    system.Kernel().RunOnGuestCoreProcess("test", [&] { service(system); });
    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    system.ShutdownMainProcess();
}

} // namespace

TEST_CASE("A screenshot readback can finish after caps:su and its game are gone",
          "[core][caps][screenshot]") {
    using namespace Service::Capture;
    using namespace std::chrono_literals;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    const auto sink = Settings::values.sink_id.GetValue();
    const auto screenshots = Common::FS::GetEdenPath(Common::FS::EdenPath::ScreenshotsDir);
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(backend);
        Settings::values.sink_id.SetValue(sink);
        Tests::RestoreEdenPath(Common::FS::EdenPath::ScreenshotsDir, screenshots);
    };
    const auto output = environment.Directory() / "shots";
    REQUIRE(std::filesystem::create_directory(output));
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, output);
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));

    HeadlessWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);
    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!system.ServiceManager().GetService<Service::Glue::Time::StaticService>("time:u")) {
        if (std::chrono::steady_clock::now() >= deadline) {
            system.ShutdownMainProcess();
            FAIL("The guest clock did not start");
        }
        std::this_thread::sleep_for(10ms);
    }

    auto released = std::make_shared<std::promise<void>>();
    auto done = released->get_future();
    auto album = std::shared_ptr<AlbumManager>{new AlbumManager{system}, [released](auto* ptr) {
        delete ptr;
        released->set_value();
    }};
    auto service = std::make_shared<IScreenShotApplicationService>(system, std::move(album));
    service->CaptureAndSaveScreenshot(AlbumReportOption::Disable);
    auto& request = system.Renderer().Settings();
    auto* destination = static_cast<u8*>(request.screenshot_bits);
    auto complete = request.screenshot_complete_callback;
    service.reset();
    system.ShutdownMainProcess();
    REQUIRE(destination != nullptr);
    REQUIRE(complete);
    REQUIRE(done.wait_for(0s) == std::future_status::timeout);
    std::memset(destination, 0x7f, 1280 * 720 * 4);
    complete(false);
    complete = {};
    REQUIRE(done.wait_for(5s) == std::future_status::ready);
    REQUIRE_FALSE(std::filesystem::is_empty(output));
}

// The button asks for a screenshot on the window's thread, while a game stops on another one.
TEST_CASE("A game that stops keeps its renderer until a screenshot request is done with it",
          "[core][screenshot]") {
    using namespace std::chrono_literals;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    Tests::InitializeTestLog();
    Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Info});
    Common::Log::SetRingCapacity(0);
    Common::Log::SetRingCapacity(1024);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
        Common::Log::Filter filter;
        filter.ParseFilterString(Settings::values.log_filter.GetValue());
        Common::Log::SetGlobalFilter(filter);
        Settings::values.renderer_backend.SetValue(backend);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    HeadlessWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    CHECK_FALSE(system.HoldRenderer());
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);

    auto renderer = system.HoldRenderer();
    CHECK(renderer);
    std::atomic<bool> stopped{false};
    std::jthread stop{[&] {
        system.RegisterHostThread();
        system.ShutdownMainProcess();
        stopped = true;
    }};
    // The stop says so in the log when it has to wait for the renderer.
    const auto waits = [] {
        return std::ranges::any_of(Common::Log::ReadRing(0), [](const auto& line) {
            return line.text.find("users of the game's state") != std::string::npos;
        });
    };
    while (!stopped && !waits()) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK_FALSE(stopped);
    CHECK_FALSE(system.HoldRenderer());
    if (renderer && !stopped) {
        CHECK(renderer->RequestScreenshot(nullptr, [](bool) {}, window.GetFramebufferLayout()));
    }
    renderer.reset();
    stop.join();
    CHECK(stopped);
    CHECK_FALSE(system.HoldRenderer());
}

// A service cut short keeps its locks and callbacks, which the next game then runs into.
TEST_CASE("Stopping a game lets the services on the guest cores return", "[core][kernel]") {
    bool returned = false;
    RunNextToGame(true, [&returned](Core::System& system) {
        Service::ServerManager::RunServer(std::make_unique<Service::ServerManager>(system));
        // As a service that waits for another one while it frees its objects.
        Kernel::Svc::SleepThread(system, 50'000'000);
        returned = true;
    });
    CHECK(returned);
}

// It registers on the service manager, and its server on the kernel, which the stop then freed.
TEST_CASE("Stopping a game waits for services that still start", "[core][kernel]") {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    SECTION("On a host thread, before the guest cores run") {
        std::atomic<bool> returned{};
        system.Kernel()
            .RunOnHostCoreProcess("test",
                                  [&] {
                                      auto server = std::make_unique<Service::ServerManager>(system);
                                      std::this_thread::sleep_for(std::chrono::milliseconds{300});
                                      server->RegisterNamedService(
                                          "test", Service::SessionRequestHandlerPtr{});
                                      Service::ServerManager::RunServer(std::move(server));
                                      returned = true;
                                  })
            .detach();
        system.ShutdownMainProcess();
        CHECK(returned);
    }
    SECTION("On the guest cores, while it uses the server of another one") {
        std::atomic<bool> first_returned{};
        std::atomic<bool> second_started{};
        bool first_ran = false;
        system.Kernel().RunOnGuestCoreProcess("first", [&] {
            Service::ServerManager::RunServer(std::make_unique<Service::ServerManager>(system));
            first_returned = true;
        });
        system.Kernel().RunOnGuestCoreProcess("second", [&] {
            second_started = true;
            Kernel::Svc::SleepThread(system, 200'000'000);
            first_ran = !first_returned;
            Service::ServerManager::RunServer(std::make_unique<Service::ServerManager>(system));
        });
        system.GPU().Start();
        system.GetCpuManager().OnGpuReady();
        system.Run();
        while (!second_started) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        system.ShutdownMainProcess();
        CHECK(first_ran);
    }
}

TEST_CASE("A game the host has no memory to start is refused instead of never running",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    const auto stop = [&system] {
        system.GPU().Start();
        system.GetCpuManager().OnGpuReady();
        system.Run();
        system.ShutdownMainProcess();
    };
    auto& buffer = system.DeviceMemory().buffer;
    // Enough for the kernel and the program, as after a game that used up the rest.
    Common::HostMemoryTestAccess::SetCommitRoom(buffer, size_t{64} << 20);
    const auto refused = system.Load(window, Common::FS::PathToUTF8String(path), params);
    if (refused == Core::SystemResultStatus::Success) {
        stop();
    }
    REQUIRE(refused == Core::SystemResultStatus::ErrorMemoryAllocation);
    CHECK_FALSE(system.IsPoweredOn());

    Common::HostMemoryTestAccess::SetCommitRoom(
        buffer, Common::HostMemoryTestAccess::UnlimitedCommitRoom);
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);
    stop();
}

TEST_CASE("A server on a guest core lets others run while its host threads end",
          "[core][kernel][server_join]") {
    // With a single core, a wait's time only passes while the guest threads are idle.
    const bool multi_core = GENERATE(true, false);
    const bool skip_loop = GENERATE(false, true);
    CAPTURE(multi_core, skip_loop);
    constexpr s32 HostThreads = 2;
    std::optional<Service::ServerManager> server;
    const auto run = [&](Core::System& system, const std::function<void()>& started,
                         const std::atomic<bool>& stop) {
        server.emplace(system);
        server->StartAdditionalHostThreads("test", HostThreads);
        started();
        if (!skip_loop) {
            server->LoopProcess();
            return;
        }
        while (!stop) {
            Kernel::Svc::SleepThread(system, 1'000'000);
        }
        server->SkipLoop();
        server.reset();
    };
    CheckHostThreadsEnd(
        multi_core, HostThreads, run,
        skip_loop ? std::function<void()>{} : [&] { server.reset(); });
}

// A game can close it while it runs, and AM's thread on the guest core then destroys it.
TEST_CASE("A Switch 2 GPU session lets others run while its host thread ends",
          "[core][kernel][server_join]") {
    // The only host thread of the session is the one that backs sparse regions.
    if (const char* const lazy = std::getenv("EDEN_NX2_SPARSE_LAZY"); lazy && lazy[0] == '0') {
        SKIP("EDEN_NX2_SPARSE_LAZY=0: the session has no host thread");
    }
    const bool multi_core = GENERATE(true, false);
    CAPTURE(multi_core);
    const auto run = [](Core::System& system, const std::function<void()>& started,
                        const std::atomic<bool>& stop) {
        auto session = std::make_shared<Service::INx2GpuSession>(system);
        started();
        while (!stop) {
            Kernel::Svc::SleepThread(system, 1'000'000);
        }
        session.reset();
    };
    CheckHostThreadsEnd(multi_core, 1, run);
}

// A service's function returns before its thread has exited. A thread that waits for the resource
// limit's lock in its exit is handed the lock, and has to run once more to give it back.
TEST_CASE("Stopping a game lets the services' threads finish their exit", "[core][kernel]") {
    using namespace std::chrono_literals;
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    auto& kernel = system.Kernel();
    Kernel::KLightLock& lock = kernel.GetSystemResourceLimit()->*Get(LimitLock{});
    const auto owner = [&lock] {
        return reinterpret_cast<Kernel::KThread*>((lock.*Get(LockTag{})).load() & ~uintptr_t{1});
    };
    // The kernel's own threads that end a core belong to no process.
    std::optional<std::chrono::steady_clock::time_point> core_end;
    const auto core_ended = [&kernel, &core_end] {
        const auto* const current = kernel.Scheduler(3).GetSchedulerCurrentThread();
        if (!core_end && current != nullptr && current->GetOwnerProcess() == nullptr &&
            current->GetThreadType() == Kernel::ThreadType::HighPriority) {
            core_end = std::chrono::steady_clock::now();
        }
        return core_end.has_value();
    };

    std::atomic<Kernel::KThread*> service{};
    std::atomic<bool> held{};
    kernel.RunOnGuestCoreProcess("test", [&] {
        Service::ServerManager::RunServer(std::make_unique<Service::ServerManager>(system));
        // The threads of the other services can wait for the lock in their exits too. The one with
        // the best priority is handed it first.
        auto* const thread = Kernel::GetCurrentThreadPointer(kernel);
        thread->SetBasePriority(kernel, thread->GetBasePriority() - 1);
        service = thread;
        while (!held) {
            Kernel::Svc::SleepThread(system, 1'000'000);
        }
    });

    // After the first of these limits, 20 s for the stop to reach the service, none can fail the
    // test on a slow machine. Past one of the others it is skipped, or the core has ended, which
    // is only wrong in less than the 2 s that the stop waits.
    bool had_service{};
    bool service_waited{};
    bool ended_early{};
    bool service_got_lock{};
    bool decided{};
    bool given_back{};
    // The holder looks at the lock and at the core until the end. Once the lock is given back the
    // stop goes on, so it waits for this before it frees the kernel, after the cores have ended.
    auto use = Core::Nx2Debug::SessionUse::Begin();
    REQUIRE(use);
    std::thread holder{[&, use_ = std::move(use)]() mutable {
        had_service = WaitUntil(20s, [&service] { return service.load() != nullptr; });
        if (!had_service) {
            held = true;
            return;
        }
        kernel.RegisterHostThread();
        auto* const self = Kernel::GetCurrentThreadPointer(kernel);
        lock.Lock();
        held = true;
        // A stop that waits for the thread keeps the core until the lock is free, but only for 2 s.
        // All the time that the lock is held has to fit in them, on a loaded machine too.
        service_waited = WaitUntil(500ms, [&] {
            Kernel::KScopedSchedulerLock sl{kernel};
            return service.load()->GetLockOwner(kernel) == self;
        });
        ended_early = service_waited && WaitUntil(500ms, core_ended);
        {
            // Nothing runs with the lock before this ends, so it is seen in the hands of the next.
            Kernel::KScopedSchedulerLock sl{kernel};
            lock.Unlock();
            service_got_lock = owner() == service;
        }
        // The thread gives it back, unless its core ends first or something else keeps the core.
        decided = WaitUntil(60s, [&] { return owner() != service || core_ended(); });
        given_back = owner() != service;
        if (!given_back && core_ended()) {
            // Without their core the threads can't do it, and the stop would never end.
            for (auto* next = owner(); next != nullptr && !next->IsDummyThread(); next = owner()) {
                lock.UnlockSlowPath(reinterpret_cast<uintptr_t>(next));
            }
        }
        use_.reset();
    }};

    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();
    std::this_thread::sleep_for(200ms);
    const auto stop_start = std::chrono::steady_clock::now();
    system.ShutdownMainProcess();
    const auto stop_time = std::chrono::steady_clock::now() - stop_start;
    holder.join();

    REQUIRE(had_service);
    if (!service_waited) {
        SKIP("the service's thread didn't reach the lock in time, so nothing can be said about the "
             "order");
    }
    // The stop itself takes long without the wait too, as it then hangs on the lock. When the core
    // ended tells the two apart.
    if (core_end && *core_end - stop_start >= 2s) {
        SKIP("the stop ran into its limit of 2 s on this machine");
    }
    if (!decided && !given_back) {
        SKIP("the core neither ended nor ran the service's thread for 60 s");
    }
    REQUIRE(service_got_lock);
    if (!ended_early && given_back && stop_time >= 2s) {
        SKIP("the services didn't stop in 2 s: the machine is slow, or the stop doesn't see their "
             "threads exit");
    }
    CHECK_FALSE(ended_early);
    CHECK(given_back);
}

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__OPENORBIS__)
// Each core has a host thread, and only the one that made the first JIT had a signal stack.
TEST_CASE("The host threads of the guest cores have a signal stack", "[core][kernel]") {
    const auto previous = Settings::values.cpu_backend.GetValue();
    SCOPE_EXIT {
        Settings::values.cpu_backend.SetValue(previous);
    };
    // Native execution installs one of its own.
    Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);
    const bool multicore = GENERATE(true, false);
    CAPTURE(multicore);
    stack_t stack{};
    stack.ss_flags = SS_DISABLE;
    RunNextToGame(multicore, [&stack](Core::System&) { sigaltstack(nullptr, &stack); });
    CHECK((stack.ss_flags & SS_DISABLE) == 0);
}
#endif
