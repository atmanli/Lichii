// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/effect/reverb.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/memory/pool_mapper.h"

namespace AudioCore::Renderer {
namespace {

using ParameterState = EffectInfoBase::ParameterState;

constexpr u32 SampleCount = 240;

s32 ToQ14(f32 value) {
    return static_cast<s32>(value * 16384.0f);
}

struct Reverb {
    explicit Reverb(u16 channels) {
        behavior.SetUserLibRevision(11);
        pool.SetCpuAddress(CpuAddr(&effect), sizeof(effect));
        pool.SetDspAddress(CpuAddr(&effect));
        processor.sample_count = SampleCount;
        processor.mix_buffers = mix_buffers;
        for (s8 i = 0; i < static_cast<s8>(MaxChannels); ++i) {
            parameter.inputs[i] = i;
            parameter.outputs[i] = static_cast<s8>(MaxChannels) + i;
        }
        parameter.channel_count_max = channels;
        parameter.channel_count = channels;
        parameter.sample_rate = ToQ14(48.0f);
        parameter.early_gain = ToQ14(1.0f);
        parameter.decay_time = ToQ14(1.0f);
        parameter.high_freq_decay_ratio = ToQ14(0.5f);
        parameter.base_gain = ToQ14(1.0f);
        parameter.wet_gain = ToQ14(1.0f);
    }

    ~Reverb() {
        // The effect keeps its state as bytes, and does not free what the lines hold.
        if (!State().pre_delay_line.buffer.empty()) {
            std::destroy_at(&State());
        }
    }

    /// What the renderer does with the game's parameters.
    void Update(ParameterState state) {
        parameter.state = state;
        EffectInfoBase::InParameterVersion2 in{};
        in.type = EffectInfoBase::Type::Reverb;
        in.is_new = state == ParameterState::Initialized;
        in.enabled = true;
        in.workbuffer = CpuAddr(&effect);
        in.workbuffer_size = 1;
        std::memcpy(in.specific.data(), &parameter, sizeof(parameter));
        BehaviorInfo::ErrorInfo error{};
        effect.Update(error, in, PoolMapper{nullptr, std::span{&pool, 1}, 1, false});
        REQUIRE(error.error_code.IsSuccess());
    }

    /// Makes the effect's command and runs it.
    void Render() {
        CommandBuffer commands{};
        commands.command_list = command_list;
        commands.memory_pool = &pool;
        commands.time_estimator = &time_estimator;
        commands.behavior = &behavior;
        commands.GenerateReverbCommand(0, effect, 0, long_pre_delay);
        REQUIRE(commands.count == 1);
        effect.UpdateForCommandGeneration();
        reinterpret_cast<ICommand*>(command_list.data())->Process(processor);
    }

    /// Samples until an impulse comes out of the first channel, or -1.
    s32 FirstEcho(s32 limit) {
        for (s32 frame = 0; frame * static_cast<s32>(SampleCount) < limit; ++frame) {
            std::ranges::fill(mix_buffers, 0);
            mix_buffers[0] = frame == 0 ? 1'000'000 : 0;
            Render();
            const auto output = std::span{mix_buffers}.subspan(MaxChannels * SampleCount);
            for (u32 i = 0; i < SampleCount; ++i) {
                if (output[i] != 0) {
                    echo = output[i];
                    return frame * static_cast<s32>(SampleCount) + static_cast<s32>(i);
                }
            }
        }
        return -1;
    }

    ReverbInfo::State& State() {
        return *reinterpret_cast<ReverbInfo::State*>(effect.GetStateBuffer());
    }

    ReverbInfo effect;
    ReverbInfo::ParameterVersion2 parameter{};
    bool long_pre_delay = true;
    s32 echo{};
    BehaviorInfo behavior;
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    CommandProcessingTimeEstimatorVersion5 time_estimator{SampleCount, 2};
    alignas(0x40) std::array<u8, 0x400> command_list{};
    std::vector<s32> mix_buffers = std::vector<s32>(2 * MaxChannels * SampleCount);
    ADSP::AudioRenderer::CommandListProcessor processor;
};

/// TapOut reads one sample before the input for index 0, and adds the sample count once when that
/// is before the line's start.
void CheckDelays(Reverb& reverb) {
    const auto& state = reverb.State();
    const auto check_tap = [&](s32 index) {
        const s32 sample_count = state.pre_delay_line.sample_count;
        REQUIRE(index >= 0);
        REQUIRE(index < sample_count);
    };
    std::ranges::for_each(state.early_delay_times, check_tap);
    check_tap(state.pre_delay_time);
    for (const auto* lines : {&state.fdn_delay_lines, &state.decay_delay_lines}) {
        for (const auto& delay_line : *lines) {
            REQUIRE(delay_line.sample_count > 0);
            REQUIRE(delay_line.sample_count <= delay_line.sample_count_max);
            REQUIRE(delay_line.sample_count_max < static_cast<s32>(delay_line.buffer.size()));
        }
    }
}

} // namespace

TEST_CASE("A new reverb has the delay and gain asked for", "[audio_core][reverb]") {
    Reverb reverb{1};
    reverb.parameter.pre_delay = ToQ14(100.0f);
    reverb.Update(ParameterState::Initialized);
    reverb.Render();
    const auto& state = reverb.State();
    CHECK(state.early_gains[4].to_float() == Catch::Approx(0.699951f).margin(0.001));
    CHECK(state.decay_delay_lines[0].decay.to_float() == Catch::Approx(0.6f).margin(0.001));
    CHECK(state.pre_delay_time == 5400);
    CHECK(state.fdn_delay_lines[3].sample_count == 6269);

    // The lines add up to two samples to it.
    const s32 echo = reverb.FirstEcho(9600);
    CHECK(echo >= 4800);
    CHECK(echo <= 4802);
    CHECK(reverb.echo == Catch::Approx(699'951).margin(100));
}

TEST_CASE("A reverb update moves a quarter of the way", "[audio_core][reverb]") {
    Reverb reverb{1};
    reverb.parameter.pre_delay = ToQ14(100.0f);
    reverb.Update(ParameterState::Initialized);
    reverb.Render();
    reverb.parameter.pre_delay = ToQ14(200.0f);
    reverb.Update(ParameterState::Updating);
    reverb.Render();
    CHECK(reverb.State().early_delay_times[0] == 6001);
    CHECK(reverb.State().pre_delay_time == 6600);
}

TEST_CASE("Stereo reverb taps keep half of their gain in every update", "[audio_core][reverb]") {
    Reverb reverb{2};
    reverb.Update(ParameterState::Initialized);
    reverb.Render();
    const auto check = [&] {
        const auto& gains = reverb.State().early_gains;
        CHECK(gains[3].to_float() == Catch::Approx(0.679993f).margin(0.001));
        CHECK(gains[4].to_float() == Catch::Approx(0.699951f / 2).margin(0.001));
        CHECK(gains[5].to_float() == Catch::Approx(0.679993f / 2).margin(0.001));
        CHECK(gains[6].to_float() == Catch::Approx(0.699951f).margin(0.001));
    };
    check();
    for (u32 i = 0; i < 20; ++i) {
        reverb.Update(ParameterState::Updating);
        reverb.Render();
    }
    check();
}

TEST_CASE("Reverb delays stay inside their lines", "[audio_core][reverb]") {
    const u16 channels = GENERATE(1, 2, 4, 6);
    const u32 early_mode = GENERATE(range(0u, ReverbInfo::NumEarlyModes));
    const s32 late_mode = GENERATE(range(0, static_cast<s32>(ReverbInfo::NumLateModes)));
    const bool long_pre_delay = GENERATE(false, true);
    const f32 line = long_pre_delay ? 350.0f : 150.0f;
    const f32 pre_delay = GENERATE_COPY(0.0f, line, 10'000.0f);
    CAPTURE(channels, early_mode, late_mode, long_pre_delay, pre_delay);

    Reverb reverb{channels};
    reverb.long_pre_delay = long_pre_delay;
    reverb.parameter.early_mode = early_mode;
    reverb.parameter.late_mode = late_mode;
    reverb.parameter.pre_delay = ToQ14(pre_delay);
    reverb.Update(ParameterState::Initialized);
    reverb.Render();

    CheckDelays(reverb);
    // The last early mode has no taps.
    if (pre_delay >= line && early_mode != 4) {
        const s32 longest = reverb.State().pre_delay_line.sample_count;
        CHECK(reverb.FirstEcho(longest + 2 * static_cast<s32>(SampleCount)) == longest);
    }
    for (u32 i = 0; i < 20; ++i) {
        reverb.Update(ParameterState::Updating);
        reverb.Render();
        CheckDelays(reverb);
    }
}

TEST_CASE("Reverb delays stay inside their lines at a tiny sample rate", "[audio_core][reverb]") {
    // Raw values, below 1 kHz: the shortest line has one sample.
    const u32 sample_rate = GENERATE(2341, 3000, 4681, 8192, 16383);
    const u32 early_mode = GENERATE(range(0u, ReverbInfo::NumEarlyModes));
    const bool long_pre_delay = GENERATE(false, true);
    CAPTURE(sample_rate, early_mode, long_pre_delay);

    Reverb reverb{2};
    reverb.long_pre_delay = long_pre_delay;
    reverb.parameter.early_mode = early_mode;
    reverb.parameter.sample_rate = sample_rate;
    reverb.Update(ParameterState::Initialized);
    reverb.Render();
    CheckDelays(reverb);
    for (u32 i = 0; i < 30; ++i) {
        reverb.Update(ParameterState::Updating);
        reverb.Render();
        CheckDelays(reverb);
    }
}

} // namespace AudioCore::Renderer
