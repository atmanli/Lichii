// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/effect/light_limiter.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/memory/pool_mapper.h"

namespace AudioCore::Renderer {
namespace {

using ParameterState = EffectInfoBase::ParameterState;

constexpr u32 SampleCount = 240;

struct Limiter {
    explicit Limiter(LightLimiterInfo::ProcessingMode mode) {
        behavior.SetUserLibRevision(11);
        // The commands use the state and the statistics that are here.
        pool.SetCpuAddress(CpuAddr(this), sizeof(*this));
        pool.SetDspAddress(CpuAddr(this));
        processor.sample_count = SampleCount;
        processor.mix_buffers = mix_buffers;
        for (s8 i = 0; i < static_cast<s8>(MaxChannels); ++i) {
            parameter.inputs[i] = i;
            parameter.outputs[i] = static_cast<s8>(MaxChannels) + i;
        }
        parameter.channel_count_max = 1;
        parameter.channel_count = 1;
        parameter.sample_rate = 48'000;
        parameter.attack_coeff = 0.02f;
        parameter.release_coeff = 0.02f;
        parameter.threshold = 0.5f;
        parameter.input_gain = 1.0f;
        parameter.output_gain = 1.0f;
        parameter.look_ahead_samples_min = 48;
        parameter.look_ahead_samples_max = 48;
        parameter.processing_mode = mode;
    }

    ~Limiter() {
        // The effect keeps its state as bytes, and does not free what the lines hold.
        if (!State().look_ahead_sample_buffers[0].empty()) {
            std::destroy_at(&State());
        }
    }

    /// What the renderer does with the game's parameters.
    void Update(ParameterState state) {
        parameter.state = state;
        EffectInfoBase::InParameterVersion2 in{};
        in.type = EffectInfoBase::Type::LightLimiter;
        in.is_new = state == ParameterState::Initialized;
        in.enabled = enabled;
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
        commands.memory_pool = command_pool;
        commands.time_estimator = &time_estimator;
        commands.behavior = &behavior;
        if (version2) {
            const auto& parameter_v2 =
                *reinterpret_cast<LightLimiterInfo::ParameterVersion2*>(effect.GetParameter());
            commands.GenerateLightLimiterCommand(0, 0, parameter_v2, statistics, State(),
                                                 effect.IsEnabled(), effect.GetWorkbuffer(-1));
        } else {
            commands.GenerateLightLimiterCommand(0, 0, Parameter(), State(), effect.IsEnabled(),
                                                 effect.GetWorkbuffer(-1));
        }
        REQUIRE(commands.count == 1);
        effect.UpdateForCommandGeneration();
        reinterpret_cast<ICommand*>(command_list.data())->Process(processor);
    }

    /// The output for a constant input, once the gain has settled.
    f32 Settle(f32 input) {
        for (u32 frame = 0; frame < 40; ++frame) {
            std::ranges::fill(std::span{mix_buffers}.first(SampleCount),
                              static_cast<s32>(input * 32768.0f));
            Render();
        }
        return static_cast<f32>(mix_buffers[(MaxChannels + 1) * SampleCount - 1]) / 32768.0f;
    }

    /// Whether the next frame comes out as it went in.
    bool Copies() {
        const auto input = std::span{mix_buffers}.first(MaxChannels * SampleCount);
        const auto output = std::span{mix_buffers}.subspan(MaxChannels * SampleCount);
        for (size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<s32>(i) + 1;
        }
        std::ranges::fill(output, -1);
        Render();
        const size_t used = parameter.channel_count * SampleCount;
        return std::ranges::equal(input.first(used), output.first(used));
    }

    const LightLimiterInfo::ParameterVersion1& Parameter() {
        return *reinterpret_cast<LightLimiterInfo::ParameterVersion1*>(effect.GetParameter());
    }

    LightLimiterInfo::State& State() {
        return *reinterpret_cast<LightLimiterInfo::State*>(effect.GetStateBuffer());
    }

    LightLimiterInfo effect;
    LightLimiterInfo::ParameterVersion2 parameter{};
    LightLimiterInfo::StatisticsInternal statistics{};
    bool enabled = true;
    bool version2 = false;
    BehaviorInfo behavior;
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    MemoryPoolInfo* command_pool = &pool;
    CommandProcessingTimeEstimatorVersion5 time_estimator{SampleCount, 2};
    alignas(0x40) std::array<u8, 0x400> command_list{};
    std::vector<s32> mix_buffers = std::vector<s32>(2 * MaxChannels * SampleCount);
    ADSP::AudioRenderer::CommandListProcessor processor;
};

} // namespace

TEST_CASE("Both light limiter modes hold a loud input at the threshold",
          "[audio_core][light_limiter]") {
    using Mode = LightLimiterInfo::ProcessingMode;
    const Mode mode = GENERATE(Mode::Mode0, Mode::Mode1);
    const f32 input = GENERATE(0.6f, 0.8f, 1.0f, 1.6f, 2.5f);
    CAPTURE(static_cast<u32>(mode), input);
    Limiter limiter{mode};
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Settle(input) == Catch::Approx(0.5f).margin(0.005));
    CHECK(limiter.State().compression_gain[0].to_float() ==
          Catch::Approx(0.5f / input).margin(0.005));
}

TEST_CASE("Both light limiter modes leave a quiet input as it is", "[audio_core][light_limiter]") {
    using Mode = LightLimiterInfo::ProcessingMode;
    const Mode mode = GENERATE(Mode::Mode0, Mode::Mode1);
    const f32 input = GENERATE(0.0f, 0.01f, 0.4f);
    CAPTURE(static_cast<u32>(mode), input);
    Limiter limiter{mode};
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Settle(input) == Catch::Approx(input).margin(0.001));
    CHECK(limiter.State().compression_gain[0].to_float() == 1.0f);
}

TEST_CASE("A light limiter copies its input while its look ahead is not valid",
          "[audio_core][light_limiter]") {
    constexpr s32 lowest = (std::numeric_limits<s32>::min)();
    constexpr s32 highest = (std::numeric_limits<s32>::max)();
    const s32 samples = GENERATE_COPY(0, -1, lowest, 48'001, highest);
    const s32 samples_max = GENERATE_COPY(48, samples);
    const bool version2 = GENERATE(false, true);
    CAPTURE(samples, samples_max, version2);

    Limiter limiter{LightLimiterInfo::ProcessingMode::Mode0};
    limiter.version2 = version2;
    const auto valid = limiter.parameter;
    auto invalid = valid;
    invalid.look_ahead_samples_min = samples;
    invalid.look_ahead_samples_max = samples_max;

    // From the start: the first valid ones make the limiter.
    limiter.parameter = invalid;
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Copies());
    CHECK(limiter.Copies());
    limiter.parameter = valid;
    limiter.Update(ParameterState::Updating);
    CHECK_FALSE(limiter.Copies());
    CHECK(limiter.Settle(1.0f) == Catch::Approx(0.5f).margin(0.005));

    // In an update: the limiter goes on with the next valid ones.
    limiter.parameter = invalid;
    limiter.Update(ParameterState::Updating);
    CHECK(limiter.Copies());
    limiter.parameter = valid;
    limiter.Update(ParameterState::Updating);
    CHECK_FALSE(limiter.Copies());
    CHECK(limiter.Settle(1.0f) == Catch::Approx(0.5f).margin(0.005));
}

TEST_CASE("A light limiter goes on when its largest look ahead is not valid",
          "[audio_core][light_limiter]") {
    constexpr s32 lowest = (std::numeric_limits<s32>::min)();
    constexpr s32 highest = (std::numeric_limits<s32>::max)();
    const auto [samples, samples_max] = GENERATE_COPY(table<s32, s32>({
        {49, 48},
        {480, 48},
        {48, 0},
        {48, -1},
        {48, lowest},
        {48, 48'001},
        {48, highest},
    }));
    CAPTURE(samples, samples_max);
    Limiter limiter{LightLimiterInfo::ProcessingMode::Mode0};
    limiter.parameter.look_ahead_samples_min = samples;
    limiter.parameter.look_ahead_samples_max = samples_max;
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Settle(1.0f) == Catch::Approx(0.5f).margin(0.005));
    CHECK(limiter.State().look_ahead_sample_offsets[0] < samples);
    CHECK(limiter.State().look_ahead_sample_buffers[0].size() <= 48'000);
}

TEST_CASE("A light limiter has room for the look ahead and channels of an update",
          "[audio_core][light_limiter]") {
    const auto [samples, samples_max] =
        GENERATE(table<s32, s32>({{1, 1}, {1, 48}, {49, 48}, {480, 480}, {48'000, 48}}));
    const u16 channels = GENERATE(1, 2, 4, 6);
    const ParameterState state = GENERATE(ParameterState::Updating, ParameterState::Updated);
    CAPTURE(samples, samples_max, channels);

    Limiter limiter{LightLimiterInfo::ProcessingMode::Mode0};
    limiter.parameter.channel_count = 2;
    limiter.Update(ParameterState::Initialized);
    CHECK_FALSE(limiter.Copies());
    const auto first = limiter.parameter;
    limiter.parameter.look_ahead_samples_min = samples;
    limiter.parameter.look_ahead_samples_max = samples_max;
    limiter.parameter.channel_count = channels;
    for (const auto& parameter : {limiter.parameter, first}) {
        limiter.parameter = parameter;
        limiter.Update(state);
        for (u32 frame = 0; frame < 3; ++frame) {
            limiter.Render();
            for (u32 i = 0; i < parameter.channel_count; ++i) {
                const auto& buffer = limiter.State().look_ahead_sample_buffers[i];
                REQUIRE(limiter.State().look_ahead_sample_offsets[i] >= 0);
                REQUIRE(limiter.State().look_ahead_sample_offsets[i] <
                        static_cast<s32>(buffer.size()));
            }
        }
    }
}

TEST_CASE("A light limiter goes on when an update stays within its largest look ahead",
          "[audio_core][light_limiter]") {
    Limiter limiter{LightLimiterInfo::ProcessingMode::Mode0};
    limiter.parameter.look_ahead_samples_max = 480;
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Settle(1.0f) == Catch::Approx(0.5f).margin(0.005));
    limiter.parameter.look_ahead_samples_min = 480;
    limiter.Update(ParameterState::Updating);
    limiter.Render();
    CHECK(limiter.State().compression_gain[0].to_float() == Catch::Approx(0.5f).margin(0.005));
}

TEST_CASE("A light limiter that was new while disabled works once enabled",
          "[audio_core][light_limiter]") {
    Limiter limiter{LightLimiterInfo::ProcessingMode::Mode0};
    limiter.enabled = false;
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Copies());
    limiter.enabled = true;
    limiter.Update(ParameterState::Updating);
    CHECK_FALSE(limiter.Copies());
    CHECK(limiter.Settle(1.0f) == Catch::Approx(0.5f).margin(0.005));
}

TEST_CASE("A light limiter starts without what the last one in its place left",
          "[audio_core][light_limiter]") {
    const bool was_disabled = GENERATE(false, true);
    CAPTURE(was_disabled);
    Limiter limiter{LightLimiterInfo::ProcessingMode::Mode0};
    const auto valid = limiter.parameter;
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Settle(1.0f) == Catch::Approx(0.5f).margin(0.005));

    // A new one, that cannot start yet.
    if (was_disabled) {
        limiter.enabled = false;
    } else {
        limiter.parameter.look_ahead_samples_min = 0;
    }
    limiter.Update(ParameterState::Initialized);
    CHECK(limiter.Copies());
    limiter.enabled = true;
    limiter.parameter = valid;
    limiter.Update(ParameterState::Updating);

    Limiter other{LightLimiterInfo::ProcessingMode::Mode0};
    other.Update(ParameterState::Initialized);
    for (u32 i = 0; i < 40; ++i) {
        CHECK_FALSE(limiter.Copies());
        CHECK_FALSE(other.Copies());
        REQUIRE(limiter.mix_buffers == other.mix_buffers);
    }
}

TEST_CASE("A light limiter resets its statistics when the game asks for it",
          "[audio_core][light_limiter]") {
    using Mode = LightLimiterInfo::ProcessingMode;
    const Mode mode = GENERATE(Mode::Mode0, Mode::Mode1);
    const bool valid = GENERATE(false, true);
    const bool enabled = GENERATE(false, true);
    const ParameterState state = GENERATE(ParameterState::Initialized, ParameterState::Updating);
    CAPTURE(static_cast<u32>(mode), valid, enabled);
    constexpr f32 OldGain = 0.125f;
    constexpr f32 OldSample = 7.0f;

    Limiter limiter{mode};
    limiter.version2 = true;
    limiter.parameter.channel_count = 2;
    limiter.parameter.statistics_enabled = true;
    limiter.Update(ParameterState::Initialized);
    limiter.Render();
    limiter.statistics.channel_compression_gain_min.fill(OldGain);
    limiter.statistics.channel_max_sample.fill(OldSample);
    if (!valid) {
        limiter.parameter.look_ahead_samples_min = 0;
    }
    limiter.enabled = enabled;

    // The input is silent, so the limiter itself changes neither.
    limiter.Update(state);
    limiter.Render();
    CHECK(limiter.statistics.channel_compression_gain_min[0] == OldGain);
    CHECK(limiter.statistics.channel_max_sample[0] == OldSample);

    limiter.parameter.statistics_reset_required = true;
    limiter.Update(state);
    limiter.Render();
    for (u32 i = 0; i < MaxChannels; ++i) {
        const bool is_reset = enabled && i < limiter.parameter.channel_count;
        CHECK(limiter.statistics.channel_compression_gain_min[i] == (is_reset ? 1.0f : OldGain));
        CHECK(limiter.statistics.channel_max_sample[i] == (is_reset ? 0.0f : OldSample));
    }

    // Only once for each time that it asks.
    limiter.statistics.channel_compression_gain_min.fill(OldGain);
    limiter.statistics.channel_max_sample.fill(OldSample);
    limiter.Render();
    CHECK(limiter.statistics.channel_compression_gain_min[0] == OldGain);
    CHECK(limiter.statistics.channel_max_sample[0] == OldSample);
}

TEST_CASE("A light limiter without a state does nothing", "[audio_core][light_limiter]") {
    Limiter limiter{LightLimiterInfo::ProcessingMode::Mode0};
    limiter.enabled = GENERATE(false, true);
    limiter.Update(ParameterState::Initialized);
    // Nothing is mapped, so the command gets no state.
    MemoryPoolInfo empty_pool{MemoryPoolInfo::Location::DSP};
    limiter.command_pool = &empty_pool;
    CHECK_FALSE(limiter.Copies());
    CHECK(limiter.mix_buffers.back() == -1);
}

} // namespace AudioCore::Renderer
