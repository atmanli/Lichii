// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "common/assert.h"
#include "video_core/renderer_vulkan/nvn/nvn_import_registry.h"

namespace Vulkan::Nvn {

bool ImportRegistry::BeingFreed(uintptr_t begin, uintptr_t end) const {
    return std::ranges::any_of(entries, [&](const Entry& entry) {
        return entry.begin < end && entry.end > begin && entry.chunk.expired();
    });
}

std::vector<ImportRegistry::Piece> ImportRegistry::Cut(u8* host, u64 size) {
    const auto begin = reinterpret_cast<uintptr_t>(host);
    const uintptr_t end = begin + size;
    struct Live {
        uintptr_t begin;
        uintptr_t end;
        std::shared_ptr<ImportedChunk> chunk;
    };
    std::vector<Live> found;
    std::unique_lock lock{mutex};
    for (;;) {
        for (const Entry& entry : entries) {
            if (entry.begin >= end || entry.end <= begin) {
                continue;
            }
            std::shared_ptr<ImportedChunk> chunk = entry.chunk.lock();
            if (chunk && entry.begin <= begin && entry.end >= end) {
                // The others found may be the last owners of theirs, which need the lock to go.
                lock.unlock();
                return {{host, size, std::move(chunk)}};
            }
            if (chunk) {
                found.push_back({entry.begin, entry.end, std::move(chunk)});
            }
        }
        if (!BeingFreed(begin, end)) {
            break;
        }
        lock.unlock();
        found.clear();
        lock.lock();
        freed.wait(lock, [&] { return !BeingFreed(begin, end); });
    }
    lock.unlock();

    std::vector<Piece> pieces;
    for (uintptr_t at = begin; at < end;) {
        // Of the imports that have this page, the one that goes on for longest
        const Live* best = nullptr;
        uintptr_t next = end;
        for (const Live& live : found) {
            if (live.begin > at) {
                next = (std::min)(next, live.begin);
            } else if (live.end > at && (best == nullptr || live.end > best->end)) {
                best = &live;
            }
        }
        const uintptr_t to = best != nullptr ? (std::min)(best->end, end) : next;
        pieces.push_back({host + (at - begin), to - at, best != nullptr ? best->chunk : nullptr});
        at = to;
    }
    return pieces;
}

std::pair<uintptr_t, uintptr_t> ImportRegistry::FreeAround(uintptr_t low, uintptr_t high,
                                                           uintptr_t keep_low,
                                                           uintptr_t keep_high) const {
    std::scoped_lock lock{mutex};
    for (const Entry& entry : entries) {
        if (entry.end <= keep_low) {
            low = (std::max)(low, entry.end);
        } else {
            high = (std::min)(high, (std::max)(entry.begin, keep_high));
        }
    }
    return {low, high};
}

void ImportRegistry::Add(const std::shared_ptr<ImportedChunk>& chunk, const u8* host, u64 size,
                         bool again) {
    const auto begin = reinterpret_cast<uintptr_t>(host);
    std::scoped_lock lock{mutex};
    ASSERT_MSG(again || std::ranges::none_of(entries,
                                             [&](const Entry& entry) {
                                                 return entry.begin < begin + size &&
                                                        entry.end > begin;
                                             }),
               "guest memory imported twice at {:#x}", begin);
    entries.push_back({begin, begin + size, chunk.get(), chunk});
}

void ImportRegistry::Remove(const ImportedChunk* chunk) {
    {
        std::scoped_lock lock{mutex};
        std::erase_if(entries, [&](const Entry& entry) { return entry.key == chunk; });
    }
    freed.notify_all();
}

} // namespace Vulkan::Nvn
