// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Vulkan::Nvn {

struct ImportedChunk;

/// The guest memory that the driver has imported, until it frees each import. No page is imported
/// twice: a pool on pages that already are uses that import.
class ImportRegistry {
public:
    struct Piece {
        u8* host{};
        u64 size{};
        std::shared_ptr<ImportedChunk> live; ///< The import that has it, or null.
    };

    /// Cuts [host, host + size) where imports begin and end. Waits for the ones being freed.
    [[nodiscard]] std::vector<Piece> Cut(u8* host, u64 size);

    /// Narrows [low, high) to end at the imports on both sides of [keep_low, keep_high), which has
    /// to be free.
    [[nodiscard]] std::pair<uintptr_t, uintptr_t> FreeAround(uintptr_t low, uintptr_t high,
                                                             uintptr_t keep_low,
                                                             uintptr_t keep_high) const;

    /// Its pages have to be free. It stays until Remove, which the import calls once it's freed.
    void Add(const std::shared_ptr<ImportedChunk>& chunk, const u8* host, u64 size);
    void Remove(const u8* host);

private:
    struct Entry {
        uintptr_t end{};
        std::weak_ptr<ImportedChunk> chunk; ///< Expired: the driver is freeing it.
    };
    using Entries = std::map<uintptr_t, Entry>;

    /// The first import that ends after address.
    [[nodiscard]] Entries::const_iterator FirstAfter(uintptr_t address) const;

    mutable std::mutex mutex;
    std::condition_variable freed;
    Entries entries;
};

} // namespace Vulkan::Nvn
