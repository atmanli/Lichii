// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "graph.hpp"

namespace fg4 {
// Use exactly the same image IDs for dependency analysis and descriptor
// writes. Tail levels can share a discard image even across different slots.
struct FallbackImages {
    int zero{};
    std::array<int, 4> discard{};

    int resolve(const Pass& pass, uint32_t binding) const {
        const bool out = binding >= 16;
        const auto slot = binding - (out ? 16 : 3);
        const auto& ids = out ? pass.out : pass.in;
        return slot < ids.size() ? ids[slot] : (out ? discard[slot % discard.size()] : zero);
    }
};

// Run once at descriptor creation. Reorder only independent dispatches inside
// each section. The first barrier also protects history from the previous frame.
template <class Bindings, class Emit>
void schedule(const Plan& plan, const FallbackImages& fallback, Bindings bindings, Emit emit) {
    if (!plan.pairedFlow) {
        for (size_t i = 0; i < plan.synthBegin; ++i)
            emit(i, true);
        return;
    }
    struct Access {
        size_t readAfter{}, writeAfter{};
    };
    size_t begin = 0;
    for (const size_t end : plan.sectionEnds) {
        std::vector<Access> deps(plan.images.size());
        std::vector<std::vector<size_t>> batches;
        for (size_t i = begin; i < end; ++i) {
            const auto& pass = plan.steps[i];
            const auto& slots = bindings(pass.id);
            auto visit = [&](auto fn) {
                for (auto b : slots) {
                    if (b < 3)
                        continue;
                    const int image = fallback.resolve(pass, b);
                    if (image != Plan::source) // external input is read-only
                        fn(deps.at(image), b >= 16);
                }
            };
            // A sample waits for the last writer. Storage may read and write,
            // so it must also wait for every previous reader of this image.
            size_t batch = 0;
            visit([&](const Access& d, bool storage) {
                batch = std::max(batch, storage ? d.writeAfter : d.readAfter);
            });
            visit([&](Access& d, bool storage) {
                d.writeAfter = std::max(d.writeAfter, batch + 1);
                if (storage)
                    d.readAfter = batch + 1;
            });
            if (batch >= batches.size())
                batches.resize(batch + 1);
            batches[batch].push_back(i);
        }
        for (const auto& batch : batches)
            for (auto i : batch)
                emit(i, i == batch.front());
        begin = end;
    }
}
} // namespace fg4
