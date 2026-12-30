// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <limits>
#include <optional>
#include <string>

#include <QApplication>
#include <fmt/format.h>

#include "common/common_types.h"
#include "common/httplib.h"

namespace GraphicsPanel {

/// GETs `path` with `client` on another thread, so that the window keeps drawing and answering
/// while the server is slow. Call it on the window's thread: it runs Qt's events until the request
/// has ended. `tick` runs there again and again with the bytes received so far. The first false
/// it returns cancels the request, and it still runs until the request has ended: that takes
/// until the connection timeout when the connection wasn't made yet. A body of more than `limit`
/// bytes is refused while it arrives. Returns the body, or nothing with `error` set.
inline std::optional<std::string> FetchResponsive(httplib::Client& client, const std::string& path,
                                                  std::string& error,
                                                  const std::function<bool(u64)>& tick = {},
                                                  u64 limit = std::numeric_limits<u64>::max()) {
    std::string body;
    std::string refused;
    std::atomic<u64> received{};
    std::atomic<bool> cancelled{};
    bool too_long{};
    std::future<httplib::Result> request = std::async(std::launch::async, [&] {
        return client.Get(
            path,
            [&refused](const httplib::Response& response) {
                if (response.status != 200) {
                    refused = fmt::format("HTTP {}", response.status);
                }
                return response.status == 200;
            },
            [&](const char* data, size_t length) {
                if (length > limit - body.size()) {
                    too_long = true;
                    return false;
                }
                body.append(data, length);
                received = body.size();
                return !cancelled;
            });
    });
    std::future<void> stopping;
    while (request.wait_for(std::chrono::milliseconds{15}) != std::future_status::ready) {
        QApplication::processEvents();
        if (tick && !tick(received) && !cancelled) {
            cancelled = true;
            // Ends a read that waits for the server. On its own thread, because stop() itself
            // waits for a connection that is still being made. TLS then writes to the closed
            // connection, which Common::Net::IgnoreBrokenPipes() (called by main) turns from a
            // signal into an error.
            stopping = std::async(std::launch::async, [&client] { client.stop(); });
        }
    }
    const httplib::Result result = request.get();
    if (stopping.valid()) {
        stopping.wait();
    }
    if (cancelled) {
        error = "cancelled";
        return std::nullopt;
    }
    if (too_long) {
        error = fmt::format("the server sent more than {} bytes", limit);
        return std::nullopt;
    }
    if (!result) {
        error = refused.empty() ? httplib::to_string(result.error()) : refused;
        return std::nullopt;
    }
    return body;
}

} // namespace GraphicsPanel
