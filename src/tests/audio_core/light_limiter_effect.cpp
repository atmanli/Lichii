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
        pool.SetCpuAddress(CpuAddr(&effect), sizeof(effect));
        pool.SetDspAddress(CpuAddr(&effect));
        processor.sample_count = SampleCount;
        processor.mix_buffers = mix_buffers;
        parameter.outputs[0] = 1;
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
        commands.GenerateLightLimiterCommand(0, 0, Parameter(), State(), effect.IsEnabled(),
                                             effect.GetWorkbuffer(-1));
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
        return static_cast<f32>(mix_buffers.back()) / 32768.0f;
    }

    const LightLimiterInfo::ParameterVersion1& Parameter() {
        return *reinterpret_cast<LightLimiterInfo::ParameterVersion1*>(effect.GetParameter());
    }

    LightLimiterInfo::State& State() {
        return *reinterpret_cast<LightLimiterInfo::State*>(effect.GetStateBuffer());
    }

    LightLimiterInfo effect;
    LightLimiterInfo::ParameterVersion2 parameter{};
    BehaviorInfo behavior;
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    CommandProcessingTimeEstimatorVersion5 time_estimator{SampleCount, 2};
    alignas(0x40) std::array<u8, 0x400> command_list{};
    std::vector<s32> mix_buffers = std::vector<s32>(2 * SampleCount);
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

} // namespace AudioCore::Renderer
