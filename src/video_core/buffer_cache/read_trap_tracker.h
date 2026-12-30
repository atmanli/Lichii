// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"
#include "common/range_sets.h"
#include "common/range_sets.inc"

namespace VideoCommon {

/// What a cache believes about the core's read traps, so that it only tells the core about pages it
/// has not armed yet.
///
/// The two have to change together. Whatever takes a trap in the core (a guest read, before it asks
/// the GPU, or an unmap) must make every cache forget those pages, and so must a read area a core
/// gets, whose reads don't ask. A page counted as armed here without its trap, or inside a core's
/// area, is not armed at the next GPU write, and the guest reads old bytes.
/// BufferCache::ReadNeedsLock tells the only reads that may skip this, and why.
///
/// So an arm that gets past this follows a read or an unmap, or is the first one: the core ends its
/// read areas at each, even if the trap was still set. A trap set again for a write no read has
/// flushed (Memory::RasterizerKeepReadTraps) stays forgotten here, so that the next arm still ends
/// the areas. A further write to that image may not arm (TextureCache::MarkModification): its trap
/// is set, and the areas leave the image out (ReadAreaLimits).
///
/// There are two exceptions:
/// - An image that a read asked for and that there was no memory to copy out
///   (TextureCache::DownloadImages). It stays unflushed without a trap, and reads get old bytes,
///   until TextureCache::TickFrame arms it again or a read beside it sets its trap.
/// - Pages that the guest unmaps from its processes and maps again without unmapping them from the
///   GPU. That tells the core and no cache, which go on counting them as armed.
class ReadTrapTracker {
public:
    /// Arms this page-aligned range. Calls `arm(address, size)` for each part that was not armed
    /// yet, the parts the core must be notified of, and returns whether there was any.
    template <typename Func>
    bool Arm(DAddr address, u64 size, Func&& arm) {
        const DAddr end = address + size;
        DAddr next = address;
        bool any = false;
        ranges.ForEachInRange(address, size, [&](DAddr lower, DAddr upper) {
            if (lower > next) {
                arm(next, lower - next);
                any = true;
            }
            next = (std::max)(next, upper);
        });
        if (next < end) {
            arm(next, end - next);
            any = true;
        }
        if (any) {
            ranges.Add(address, size);
        }
        return any;
    }

    /// Returns whether the core must be notified to arm this page-aligned range.
    bool Arm(DAddr address, u64 size) {
        return Arm(address, size, [](DAddr, u64) {});
    }

    /// Whether any part of this range counts as armed.
    [[nodiscard]] bool Armed(DAddr address, u64 size) const {
        return ranges.Intersects(address, size);
    }

    /// A CPU read consumes the core's trap; unmapping also forgets the range.
    void Subtract(DAddr address, u64 size) {
        ranges.Subtract(address, size);
    }

private:
    Common::RangeSet<DAddr> ranges;
};

} // namespace VideoCommon
