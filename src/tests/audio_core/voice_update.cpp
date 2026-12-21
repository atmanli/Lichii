// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_template_test_macros.hpp>

#include "audio_core/common/feature_support.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/voice/voice_context.h"

namespace AudioCore::Renderer {

TEMPLATE_TEST_CASE("Voice updates validate active record indices", "[audio][voice_update]",
                   VoiceInfo::InParameter, VoiceInfo::InParameter2) {
    constexpr u32 VoiceCount = MaxChannels;
    constexpr size_t HeaderSize = 0x40;
    std::array<VoiceInfo*, VoiceCount> sorted{};
    std::array<VoiceInfo, VoiceCount> voices{};
    std::array resources{VoiceChannelResource{0}, VoiceChannelResource{1}, VoiceChannelResource{2},
                         VoiceChannelResource{3}, VoiceChannelResource{4}, VoiceChannelResource{5}};
    std::array<VoiceState, VoiceCount> cpu_states{};
    std::array<VoiceState, VoiceCount> dsp_states{};
    VoiceContext context;
    context.Initialize(sorted, voices, resources, cpu_states, dsp_states, VoiceCount);

    BehaviorInfo behavior;
    behavior.SetUserLibRevision(EncodeRevision(sizeof(TestType) == 0x188 ? 15 : 14, false));

    std::array<TestType, VoiceCount> records{};
    auto& record = records[0];
    record.id = VoiceCount - 1;
    record.in_use = true;
    record.is_new = true;
    record.channel_count = 1;
    record.channel_resource_ids[0] = VoiceCount - 1;
    record.channel_resource_ids[1] = VoiceCount;
    cpu_states.back().played_sample_count = 42;
    bool accepted = false;

    SECTION("Voice ID outside the context") {
        record.id = VoiceCount;
    }
    SECTION("Used resource ID outside the context") {
        record.channel_count = 2;
    }
    SECTION("Active voice with no channels") {
        record.channel_count = 0;
    }
    SECTION("Channel count exceeds the supported maximum") {
        record.channel_count = MaxChannels + 1;
    }
    SECTION("Unused resource IDs are ignored") {
        accepted = true;
    }
    SECTION("Maximum supported channel count") {
        record.channel_count = MaxChannels;
        for (u32 i = 0; i < MaxChannels; ++i) {
            record.channel_resource_ids[i] = i;
        }
        accepted = true;
    }
    SECTION("Inactive voice is ignored") {
        record.in_use = false;
        record.id = VoiceCount;
        record.channel_count = 0;
        accepted = true;
    }

    alignas(TestType) std::array<u8, HeaderSize + sizeof(records)> input{};
    alignas(VoiceInfo::OutStatus)
        std::array<u8, HeaderSize + VoiceCount * sizeof(VoiceInfo::OutStatus)> output{};
    const u32 voice_size = sizeof(records);
    std::memcpy(input.data() + 0x0C, &voice_size, sizeof(voice_size));
    std::memcpy(input.data() + HeaderSize, records.data(), sizeof(records));

    InfoUpdater updater(input, output, nullptr, behavior);
    const auto result = updater.UpdateVoices(context, {}, 0);
    REQUIRE(result == (accepted ? ResultSuccess : Service::Audio::ResultInvalidUpdateInfo));
    const bool updated = accepted && record.in_use;
    CHECK(voices.back().in_use == updated);
    CHECK(cpu_states.back().played_sample_count == (updated ? 0 : 42));
}

} // namespace AudioCore::Renderer
