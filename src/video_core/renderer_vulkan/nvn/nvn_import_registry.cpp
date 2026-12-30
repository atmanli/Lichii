// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <iterator>

#include "common/assert.h"
#include "video_core/renderer_vulkan/nvn/nvn_import_registry.h"

namespace Vulkan::Nvn {

ImportRegistry::Entries::const_iterator ImportRegistry::FirstAfter(uintptr_t address) const {
    auto it = entries.upper_bound(address);
    if (it != entries.begin() && std::prev(it)->second.end > address) {
        --it;
    }
    return it;
}

std::vector<ImportRegistry::Piece> ImportRegistry::Cut(u8* host, u64 size) {
    const auto begin = reinterpret_cast<uintptr_t>(host);
    const uintptr_t end = begin + size;
    std::vector<Piece> pieces;
    const auto add = [&](uintptr_t from, uintptr_t to, std::shared_ptr<ImportedChunk> live) {
        pieces.push_back({host + (from - begin), to - from, std::move(live)});
    };
    std::unique_lock lock{mutex};
    for (;;) {
        pieces.clear();
        bool being_freed = false;
        uintptr_t at = begin;
        for (auto it = FirstAfter(begin); it != entries.end() && it->first < end; ++it) {
            std::shared_ptr<ImportedChunk> live = it->second.chunk.lock();
            if (!live) {
                being_freed = true;
                break;
            }
            const uintptr_t from = (std::max)(it->first, begin);
            const uintptr_t to = (std::min)(it->second.end, end);
            if (from > at) {
                add(at, from, nullptr);
            }
            add(from, to, std::move(live));
            at = to;
        }
        if (!being_freed) {
            if (at < end) {
                add(at, end, nullptr);
            }
            return pieces;
        }
        // One of these may be the last owner of its import, which needs the lock to go.
        lock.unlock();
        pieces.clear();
        lock.lock();
        freed.wait(lock, [&] {
            for (auto it = FirstAfter(begin); it != entries.end() && it->first < end; ++it) {
                if (it->second.chunk.expired()) {
                    return false;
                }
            }
            return true;
        });
    }
}

std::pair<uintptr_t, uintptr_t> ImportRegistry::FreeAround(uintptr_t low, uintptr_t high,
                                                           uintptr_t keep_low,
                                                           uintptr_t keep_high) const {
    std::scoped_lock lock{mutex};
    const auto next = FirstAfter(keep_low);
    if (next != entries.end()) {
        high = (std::min)(high, (std::max)(next->first, keep_high));
    }
    if (next != entries.begin()) {
        low = (std::max)(low, std::prev(next)->second.end);
    }
    return {low, high};
}

void ImportRegistry::Add(const std::shared_ptr<ImportedChunk>& chunk, const u8* host, u64 size) {
    const auto begin = reinterpret_cast<uintptr_t>(host);
    std::scoped_lock lock{mutex};
    const auto next = FirstAfter(begin);
    ASSERT_MSG(next == entries.end() || next->first >= begin + size,
               "guest memory imported twice at {:#x}", begin);
    entries.insert_or_assign(begin, Entry{begin + size, chunk});
}

void ImportRegistry::Remove(const u8* host) {
    {
        std::scoped_lock lock{mutex};
        entries.erase(reinterpret_cast<uintptr_t>(host));
    }
    freed.notify_all();
}

} // namespace Vulkan::Nvn
