// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
#include "audio_core/renderer/effect/effect_context.h"
#include "audio_core/renderer/mix/mix_context.h"
#include "audio_core/renderer/mix/mix_info.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "common/common_types.h"

namespace {

using AudioCore::AudioRendererParameterInternal;
using AudioCore::WorkbufferAllocator;
using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::EffectContext;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::MixContext;
using AudioCore::Renderer::MixInfo;
using AudioCore::Renderer::SplitterContext;

constexpr s32 MixCount{1};
constexpr u64 UpdateHeaderSize{0x40};
constexpr u64 SplitterHeaderSize{0x20};
constexpr u64 DirtySize{sizeof(MixInfo::InDirtyParameter)};
constexpr u64 RecordSize{sizeof(MixInfo::InParameter)};
constexpr u64 MixSectionSize{DirtySize + MixCount * RecordSize};

// One update buffer holding a minimal splitter section followed by a mix section,
// exactly as the renderer's sequential section walk consumes them.
struct SplitterSizeFixture {
    SplitterSizeFixture() {
        // Revision 7: splitter supported, dirty mix records.
        behaviour.SetUserLibRevision(7);
        mix_context.Initialize(sorted, infos, MixCount, effect_order, 0, node_states,
                               node_states.size(), edge_matrix, edge_matrix.size());
        AudioRendererParameterInternal params{};
        params.splitter_infos = 1;
        params.splitter_destinations = 1;
        splitter_context.Initialize(behaviour, params, allocator);

        input.assign(UpdateHeaderSize + SplitterHeaderSize + MixSectionSize, 0);
        output.assign(UpdateHeaderSize, 0);

        write_u32(0x00, 7);
        write_u32(0x18, static_cast<u32>(MixSectionSize));  // mix_size
        write_u32(0x24, static_cast<u32>(SplitterHeaderSize));  // splitter_size

        u8* splitter_section{input.data() + UpdateHeaderSize};
        const u32 header_magic{AudioCore::GetSplitterInParamHeaderMagic()};
        std::memcpy(splitter_section, &header_magic, sizeof(header_magic));
        // info_count and destination_count stay zero: no records follow the header.

        u8* mix_section{splitter_section + SplitterHeaderSize};
        auto* dirty{reinterpret_cast<MixInfo::InDirtyParameter*>(mix_section)};
        dirty->count = MixCount;
        auto* record{reinterpret_cast<MixInfo::InParameter*>(mix_section + DirtySize)};
        record->in_use = true;
        record->buffer_count = 0;
        record->mix_id = 0;
        record->dest_mix_id = AudioCore::UnusedMixId;
        record->dest_splitter_id = AudioCore::UnusedSplitterId;
    }

    void write_u32(const u64 offset, const u32 value) {
        std::memcpy(input.data() + offset, &value, sizeof(value));
    }

    void write_splitter_size(const u32 value) {
        write_u32(0x24, value);
    }

    // Walk the splitter then mix sections on one updater, as System::Update does.
    Result RunSections() {
        InfoUpdater updater{input, output, nullptr, behaviour};
        const auto splitter_result{updater.UpdateSplitterInfo(splitter_context)};
        if (splitter_result.IsError()) {
            return splitter_result;
        }
        return updater.UpdateMixes(mix_context, 1, effect_context, splitter_context);
    }

    BehaviorInfo behaviour{};
    std::array<s32, 4> effect_order{};
    std::array<MixInfo, MixCount> infos{MixInfo{effect_order, 0, behaviour}};
    std::array<MixInfo*, MixCount> sorted{&infos[0]};
    std::array<u8, 0x400> node_states{};
    std::array<u8, 0x400> edge_matrix{};
    MixContext mix_context{};
    EffectContext effect_context{};
    std::array<u8, 0x2000> workbuffer{};
    WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    SplitterContext splitter_context{};
    std::vector<u8> input{};
    std::vector<u8> output{};
};

} // namespace

TEST_CASE("An honest splitter section size walks into the mix section", "[audio_core]") {
    SplitterSizeFixture fixture{};
    REQUIRE(fixture.RunSections().IsSuccess());
}

TEST_CASE("A guest splitter section size past the buffer is rejected", "[audio_core]") {
    SplitterSizeFixture fixture{};

    // Without the check, the input cursor lands far past the update buffer and the
    // mix section parse reads unmapped memory.
    fixture.write_splitter_size(0x7FFFFFF0);
    REQUIRE(fixture.RunSections().IsError());
}

TEST_CASE("A modestly wrong splitter section size is rejected", "[audio_core]") {
    SplitterSizeFixture fixture{};

    // One byte past the real buffer end.
    fixture.write_splitter_size(SplitterHeaderSize + MixSectionSize + 1);
    REQUIRE(fixture.RunSections().IsError());
}
