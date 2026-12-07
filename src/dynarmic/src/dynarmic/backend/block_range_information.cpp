// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/block_range_information.h"

#include <algorithm>

#include <boost/icl/interval_set.hpp>
#include "common/common_types.h"
#include "common/container/unordered_set.h"

namespace Dynarmic::Backend {

template<typename P>
void BlockRangeInformation<P>::AddRange(boost::icl::discrete_interval<P> range, IR::LocationDescriptor location) {
    if (boost::icl::is_empty(range)) {
        return;
    }

    const P first = boost::icl::first(range);
    const P last = boost::icl::last(range);
    const P first_page = first >> PageBits;
    const P last_page = last >> PageBits;
    for (P page = first_page;; ++page) {
        pages[page].push_back({first, last, location});
        if (page == last_page) {
            break;
        }
    }
}

template<typename P>
void BlockRangeInformation<P>::ClearCache() {
    pages.clear();
}

template<typename P>
::Common::unordered_set<IR::LocationDescriptor> BlockRangeInformation<P>::InvalidateRanges(const boost::icl::interval_set<P>& invalidated) {
    ::Common::unordered_set<IR::LocationDescriptor> erase_locations;
    if (pages.empty() || invalidated.empty()) {
        return erase_locations;
    }

    std::vector<Range> cross_page_erased;
    const auto erase_from_bucket = [&](std::vector<Range>& bucket, P inv_first, P inv_last) {
        std::erase_if(bucket, [&](const Range& range) {
            if (range.first <= inv_last && inv_first <= range.last) {
                erase_locations.insert(range.location);
                if ((range.first >> PageBits) != (range.last >> PageBits)) {
                    cross_page_erased.push_back(range);
                }
                return true;
            }
            return false;
        });
    };

    for (const auto& interval : invalidated) {
        if (boost::icl::is_empty(interval)) {
            continue;
        }
        const P inv_first = boost::icl::first(interval);
        const P inv_last = boost::icl::last(interval);
        const P first_page = inv_first >> PageBits;
        const P last_page = inv_last >> PageBits;

        if (static_cast<std::size_t>(last_page - first_page) >= pages.size()) {
            for (auto it = pages.begin(); it != pages.end();) {
                if (it->first >= first_page && it->first <= last_page) {
                    erase_from_bucket(it->second, inv_first, inv_last);
                    if (it->second.empty()) {
                        it = pages.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        } else {
            for (P page = first_page;; ++page) {
                if (auto it = pages.find(page); it != pages.end()) {
                    erase_from_bucket(it->second, inv_first, inv_last);
                    if (it->second.empty()) {
                        pages.erase(it);
                    }
                }
                if (page == last_page) {
                    break;
                }
            }
        }
    }

    for (const Range& retired : cross_page_erased) {
        const P first_page = retired.first >> PageBits;
        const P last_page = retired.last >> PageBits;
        for (P page = first_page;; ++page) {
            if (auto it = pages.find(page); it != pages.end()) {
                std::erase_if(it->second, [&](const Range& range) {
                    return range.first == retired.first && range.last == retired.last &&
                           range.location == retired.location;
                });
                if (it->second.empty()) {
                    pages.erase(it);
                }
            }
            if (page == last_page) {
                break;
            }
        }
    }
    return erase_locations;
}

template class BlockRangeInformation<u32>;
template class BlockRangeInformation<u64>;

}  // namespace Dynarmic::Backend
