// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Vulkan::Nvn {

struct ImportedChunk;

/// The guest memory that the driver has imported, until it frees each import. A pool on pages that
/// an import has uses that import. Only one that is partly on them is imported again, whole.
class ImportRegistry {
public:
    struct Piece {
        u8* host{};
        u64 size{};
        std::shared_ptr<ImportedChunk> live; ///< The import that has it, or null.
    };

    /// One piece if an import has all of [host, host + size). Else it's cut where imports begin and
    /// end, after waiting for the ones being freed.
    [[nodiscard]] std::vector<Piece> Cut(u8* host, u64 size);

    /// Narrows [low, high) to end at the imports on both sides of [keep_low, keep_high), which has
    /// to be free.
    [[nodiscard]] std::pair<uintptr_t, uintptr_t> FreeAround(uintptr_t low, uintptr_t high,
                                                             uintptr_t keep_low,
                                                             uintptr_t keep_high) const;

    /// Its pages have to be free, unless it's again: a second import of some of them. It stays
    /// until Remove, which the import calls once it's freed.
    void Add(const std::shared_ptr<ImportedChunk>& chunk, const u8* host, u64 size,
             bool again = false);
    void Remove(const ImportedChunk* chunk);

private:
    struct Entry {
        uintptr_t begin{};
        uintptr_t end{};
        const ImportedChunk* key{};
        std::weak_ptr<ImportedChunk> chunk; ///< Expired: the driver is freeing it.
    };

    /// Whether one of the imports in [begin, end) is being freed.
    [[nodiscard]] bool BeingFreed(uintptr_t begin, uintptr_t end) const;

    mutable std::mutex mutex;
    std::condition_variable freed;
    std::vector<Entry> entries;
};

} // namespace Vulkan::Nvn
