// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/common.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
#include "audio_core/renderer/voice/voice_channel_resource.h"
#include "audio_core/renderer/voice/voice_context.h"
#include "audio_core/renderer/voice/voice_info.h"
#include "audio_core/renderer/voice/voice_state.h"
#include "common/common_types.h"

namespace {

using AudioCore::MaxChannels;
using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::VoiceChannelResource;
using AudioCore::Renderer::VoiceContext;
using AudioCore::Renderer::VoiceInfo;
using AudioCore::Renderer::VoiceState;

constexpr u32 VoiceCount{1};
constexpr u32 StateCount{MaxChannels};
constexpr u32 RecordSize{sizeof(VoiceInfo::InParameter)};

struct VoiceUpdateFixture {
    VoiceUpdateFixture() {
        behaviour.SetUserLibRevision(7);
        for (u32 i = 0; i < VoiceCount; i++) {
            sorted.push_back(&infos[i]);
            channel_resources.emplace_back(i);
        }
        voice_context.Initialize(sorted, infos, channel_resources, cpu_states, dsp_states,
                                 VoiceCount);
    }

    // Build an input buffer holding one voice update with the given id, channel count and
    // first channel resource id, then run the voices section over it.
    Result RunVoiceUpdate(u32 voice_id, u32 channel_count, u32 first_resource_id, bool is_new,
                          u16 wave_buffer_index = 0) {
        std::vector<u8> input(0x40 + RecordSize, 0);
        std::vector<u8> output(0x40 + sizeof(VoiceInfo::OutStatus), 0);

        // UpdateDataHeader is private to InfoUpdater; lay out the 0x40-byte header by offset.
        // 0x00 revision, 0x0C voices section size, 0x3C total header size.
        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x0C, RecordSize);
        write_u32(0x3C, 0x40);

        auto* record{reinterpret_cast<VoiceInfo::InParameter*>(input.data() + 0x40)};
        record->id = voice_id;
        record->is_new = is_new;
        record->in_use = true;
        record->channel_count = channel_count;
        record->wave_buffer_index = wave_buffer_index;
        record->channel_resource_ids.fill(0);
        record->channel_resource_ids[0] = first_resource_id;

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateVoices(voice_context, {}, 0);
    }

    BehaviorInfo behaviour{};
    // Heap buffers so a one-past access lands in a sanitizer redzone rather than a
    // neighbouring fixture member.
    std::vector<VoiceInfo> infos{VoiceCount};
    std::vector<VoiceInfo*> sorted{};
    std::vector<VoiceChannelResource> channel_resources{};
    std::vector<VoiceState> cpu_states{StateCount};
    std::vector<VoiceState> dsp_states{StateCount};
    VoiceContext voice_context{};
};

} // namespace

TEST_CASE("Voice updates reject a channel count past MaxChannels", "[audio][renderer][voice]") {
    VoiceUpdateFixture fixture;

    // One past the host channel limit; the state array in the updater holds MaxChannels.
    REQUIRE(fixture.RunVoiceUpdate(0, MaxChannels + 1, 0, false) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Voice updates reject an out-of-range voice id", "[audio][renderer][voice]") {
    VoiceUpdateFixture fixture;

    // One past the end of the context's voice array.
    REQUIRE(fixture.RunVoiceUpdate(VoiceCount, 1, 0, true) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Voice updates reject an out-of-range channel resource id",
          "[audio][renderer][voice]") {
    VoiceUpdateFixture fixture;

    // One past the end of the context's voice state array.
    REQUIRE(fixture.RunVoiceUpdate(0, 1, StateCount, true) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Voice updates reject a voice in use with no channels", "[audio][renderer][voice]") {
    VoiceUpdateFixture fixture;

    REQUIRE(fixture.RunVoiceUpdate(0, 0, 0, false) == Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Voice updates reject a wave buffer index past the voice's buffers",
          "[audio][renderer][voice]") {
    VoiceUpdateFixture fixture;

    REQUIRE(fixture.RunVoiceUpdate(0, 1, 0, false, AudioCore::MaxWaveBuffers) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Voice updates accept in-range ids and channel counts", "[audio][renderer][voice]") {
    VoiceUpdateFixture fixture;

    REQUIRE(fixture.RunVoiceUpdate(0, 1, 0, false).IsSuccess());
    REQUIRE(fixture.RunVoiceUpdate(0, MaxChannels, 0, false).IsSuccess());
}
