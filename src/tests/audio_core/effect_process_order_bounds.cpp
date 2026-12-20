// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/common.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
#include "audio_core/renderer/effect/effect_context.h"
#include "audio_core/renderer/effect/effect_info_base.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/mix/mix_context.h"
#include "audio_core/renderer/mix/mix_info.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "common/common_types.h"

namespace {

using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::EffectContext;
using AudioCore::Renderer::EffectInfoBase;
using AudioCore::Renderer::EffectResultState;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::MemoryPoolInfo;
using AudioCore::Renderer::MixContext;
using AudioCore::Renderer::MixInfo;
using AudioCore::Renderer::SplitterContext;

constexpr u32 EffectRecordSize{sizeof(EffectInfoBase::InParameterVersion1)};
constexpr u32 MixRecordSize{sizeof(MixInfo::InParameter)};

struct EffectOrderFixture {
    EffectOrderFixture() {
        // Revision 1: version-1 effect updates, full (non-dirty) mix updates.
        behaviour.SetUserLibRevision(1);
        mix_context.Initialize(sorted, infos, 1, effect_order, 1, node_states,
                               node_states.size(), edge_matrix, edge_matrix.size());
        effect_context.Initialize(effect_span, 1, result_states_cpu, result_states_dsp, 0);
    }

    // Run a version-1 effect update carrying one record with the given mix id and
    // processing order, both guest-controlled.
    Result RunEffectUpdate(const u32 mix_id, const u32 process_order) {
        std::vector<u8> input(0x40 + EffectRecordSize, 0);
        std::vector<u8> output(0x40 + 0x10, 0);

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 1);
        write_u32(0x14, EffectRecordSize);
        write_u32(0x3C, 0x40);

        auto* param{
            reinterpret_cast<EffectInfoBase::InParameterVersion1*>(input.data() + 0x40)};
        param->type = EffectInfoBase::Type::Mix;
        param->is_new = true;
        param->enabled = true;
        param->mix_id = mix_id;
        param->workbuffer = 0;
        param->workbuffer_size = 0;
        param->process_order = process_order;

        InfoUpdater updater{input, output, nullptr, behaviour};
        std::span<MemoryPoolInfo> pools{};
        return updater.UpdateEffects(effect_context, false, pools, 0);
    }

    // Run a full mix update so MixInfo::Update() walks the effect context and writes the
    // processing order buffer.
    Result RunMixUpdate() {
        std::vector<u8> input(0x40 + MixRecordSize, 0);
        std::vector<u8> output(0x40, 0);

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 1);
        write_u32(0x18, MixRecordSize);
        write_u32(0x3C, 0x40);

        auto* record{reinterpret_cast<MixInfo::InParameter*>(input.data() + 0x40)};
        record->in_use = true;
        record->buffer_count = 0;
        record->mix_id = 0;
        record->dest_mix_id = AudioCore::UnusedMixId;
        record->dest_splitter_id = AudioCore::UnusedSplitterId;

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateMixes(mix_context, 1, effect_context, splitter_context);
    }

    BehaviorInfo behaviour{};
    std::array<s32, 1> effect_order{-1};
    std::array<MixInfo, 1> infos{MixInfo{effect_order, 1, behaviour}};
    std::array<MixInfo*, 1> sorted{&infos[0]};
    std::array<u8, 16> node_states{};
    std::array<u8, 16> edge_matrix{};
    MixContext mix_context{};
    alignas(0x10) std::array<u8, 0x1000> effect_slot{};
    EffectInfoBase* effect{std::construct_at(
        reinterpret_cast<EffectInfoBase*>(effect_slot.data()))};
    std::span<EffectInfoBase> effect_span{effect, 1};
    std::array<EffectResultState, 1> result_states_cpu{};
    std::array<EffectResultState, 1> result_states_dsp{};
    EffectContext effect_context{};
    SplitterContext splitter_context{};
};

} // namespace

TEST_CASE("Effect processing orders index the order buffer in range",
          "[audio][renderer][mix]") {
    EffectOrderFixture fixture;

    // A negative processing order (u32 from the guest, read back as s32) must not index
    // the order buffer.
    REQUIRE(fixture.RunEffectUpdate(0, 0x80000000).IsSuccess());
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(fixture.effect_order[0] == -1);

    // One past the end of the mix's order buffer is out of range too.
    REQUIRE(fixture.RunEffectUpdate(0, 1).IsSuccess());
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(fixture.effect_order[0] == -1);

    // An in-range order is applied.
    REQUIRE(fixture.RunEffectUpdate(0, 0).IsSuccess());
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(fixture.effect_order[0] == 0);

    // An effect routed to a different mix does not touch this mix's order buffer.
    REQUIRE(fixture.RunEffectUpdate(7, 0).IsSuccess());
    fixture.effect_order[0] = -1;
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(fixture.effect_order[0] == -1);
}
