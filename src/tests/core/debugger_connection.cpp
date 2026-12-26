// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <thread>

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/debugger/debugger.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "tests/core/system_test_context.h"

using boost::asio::ip::tcp;
using namespace std::chrono_literals;

namespace {

tcp::endpoint FreePort() {
    boost::asio::io_context io;
    tcp::acceptor acceptor{io, {boost::asio::ip::address_v4::loopback(), 0}};
    return acceptor.local_endpoint();
}

/// Connects, and returns how the connection ended within 10 s.
boost::system::error_code ConnectAndWait(const tcp::endpoint& server) {
    boost::asio::io_context io;
    tcp::socket client{io};
    boost::system::error_code error;
    // The server's thread may not listen yet.
    for (int tries = 0; tries < 200; ++tries) {
        client.close();
        client.connect(server, error);
        if (!error) {
            break;
        }
        std::this_thread::sleep_for(50ms);
    }
    if (error) {
        return error;
    }
    std::array<char, 16> data;
    error = boost::asio::error::timed_out;
    client.async_read_some(boost::asio::buffer(data),
                           [&error](const boost::system::error_code& result, std::size_t) {
                               error = result;
                           });
    io.run_for(10s);
    return error;
}

} // namespace

// The server listens until the shutdown has ended, and the game's process goes earlier: a client
// that connects again as soon as it is disconnected comes in between.
TEST_CASE("The GDB stub turns a client away when no process is left", "[core][debugger]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const auto server = FreePort();
    Core::Debugger debugger{system, server.port()};

    CHECK(ConnectAndWait(server) == boost::asio::error::eof);
    // It still answers the next one.
    CHECK(ConnectAndWait(server) == boost::asio::error::eof);
}

// The server listens before the game's first thread exists, and an ended thread stays in the list
// for as long as something holds it.
TEST_CASE("The GDB stub turns a client away when the process has no live thread",
          "[core][debugger]") {
    const bool ended_thread = GENERATE(false, true);
    CAPTURE(ended_thread);
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread host{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &host, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&host);
    REQUIRE(kernel.Initialize().IsSuccess());
    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    kernel.AppendNewProcess(process);
    Kernel::KThread ended{kernel};
    REQUIRE(
        Kernel::KThread::InitializeHighPriorityThread(system, &ended, {}, 0, 0).IsSuccess());
    REQUIRE(ended.RequestTerminate(kernel) == Kernel::ThreadState::Terminated);
    if (ended_thread) {
        process->RegisterThread(kernel, &ended);
    }
    {
        const auto server = FreePort();
        Core::Debugger debugger{system, server.port()};
        CHECK(ConnectAndWait(server) == boost::asio::error::eof);
    }

    if (ended_thread) {
        process->UnregisterThread(kernel, &ended);
    }
    kernel.RemoveProcess(process);
    process->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    CHECK(kernel.Shutdown());
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&host);
}
