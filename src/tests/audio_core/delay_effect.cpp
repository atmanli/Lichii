// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/effect/delay.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/memory/pool_mapper.h"

namespace AudioCore::Renderer {
namespace {

using ParameterState = EffectInfoBase::ParameterState;

constexpr u32 SampleCount = 240;

struct Delay {
    explicit Delay(u16 channels) {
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
        parameter.delay_time_max = 100;
        parameter.delay_time = 10;
        parameter.sample_rate = 48'000;
        parameter.in_gain = 1.0f;
        parameter.feedback_gain = 0.5f;
        parameter.wet_gain = 1.0f;
        parameter.lowpass_amount = 0.1f;
    }

    ~Delay() {
        // The effect keeps its state as bytes, and does not free what the lines hold.
        if (!State().delay_lines[0].buffer.empty()) {
            std::destroy_at(&State());
        }
    }

    /// What the renderer does with the game's parameters.
    void Update(ParameterState state) {
        parameter.state = state;
        EffectInfoBase::InParameterVersion2 in{};
        in.type = EffectInfoBase::Type::Delay;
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
        commands.GenerateDelayCommand(0, effect, 0);
        REQUIRE(commands.count == 1);
        effect.UpdateForCommandGeneration();
        reinterpret_cast<ICommand*>(command_list.data())->Process(processor);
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

    DelayInfo::State& State() {
        return *reinterpret_cast<DelayInfo::State*>(effect.GetStateBuffer());
    }

    DelayInfo effect;
    DelayInfo::ParameterVersion1 parameter{};
    bool enabled = true;
    BehaviorInfo behavior;
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    MemoryPoolInfo* command_pool = &pool;
    CommandProcessingTimeEstimatorVersion5 time_estimator{SampleCount, 2};
    alignas(0x40) std::array<u8, 0x400> command_list{};
    std::vector<s32> mix_buffers = std::vector<s32>(2 * MaxChannels * SampleCount);
    ADSP::AudioRenderer::CommandListProcessor processor;
};

/// Every channel in use has a line, and its position is inside.
void CheckLines(Delay& delay) {
    for (u32 i = 0; i < delay.parameter.channel_count; ++i) {
        const auto& line = delay.State().delay_lines[i];
        REQUIRE(line.buffer.size() == 480);
        REQUIRE(line.buffer_pos < line.buffer.size());
    }
}

} // namespace

TEST_CASE("A delay that was new while disabled works once enabled", "[audio_core][delay]") {
    const u16 channels = GENERATE(1, 2, 4, 6);
    const ParameterState state = GENERATE(ParameterState::Updating, ParameterState::Updated);
    CAPTURE(channels);
    Delay delay{channels};
    delay.enabled = false;
    delay.Update(ParameterState::Initialized);
    CHECK(delay.Copies());
    delay.enabled = true;
    delay.Update(state);
    CHECK_FALSE(delay.Copies());
    CheckLines(delay);
}

TEST_CASE("A delay has a line for every channel of an update", "[audio_core][delay]") {
    const u16 first = GENERATE(1, 2, 4, 6);
    const u16 second = GENERATE(1, 2, 4, 6);
    CAPTURE(first, second);
    Delay delay{first};
    delay.Update(ParameterState::Initialized);
    CHECK_FALSE(delay.Copies());
    CheckLines(delay);
    const u32 position = delay.State().delay_lines[0].buffer_pos;
    delay.parameter.channel_count = second;
    delay.Update(ParameterState::Updating);
    CHECK_FALSE(delay.Copies());
    CheckLines(delay);
    if (second <= first) {
        // The lines go on.
        CHECK(delay.State().delay_lines[0].buffer_pos == (position + SampleCount) % 480);
    }
}

TEST_CASE("A delay starts without what the last one in its place left", "[audio_core][delay]") {
    Delay delay{2};
    delay.Update(ParameterState::Initialized);
    for (u32 i = 0; i < 40; ++i) {
        CHECK_FALSE(delay.Copies());
    }

    // A new one, that cannot start yet.
    delay.enabled = false;
    delay.Update(ParameterState::Initialized);
    CHECK(delay.Copies());
    delay.enabled = true;
    delay.Update(ParameterState::Updating);

    Delay other{2};
    other.Update(ParameterState::Initialized);
    for (u32 i = 0; i < 40; ++i) {
        CHECK_FALSE(delay.Copies());
        CHECK_FALSE(other.Copies());
        REQUIRE(delay.mix_buffers == other.mix_buffers);
    }
}

TEST_CASE("A delay without a state does nothing", "[audio_core][delay]") {
    Delay delay{2};
    delay.enabled = GENERATE(false, true);
    delay.Update(ParameterState::Initialized);
    // Nothing is mapped, so the command gets no state.
    MemoryPoolInfo empty_pool{MemoryPoolInfo::Location::DSP};
    delay.command_pool = &empty_pool;
    CHECK_FALSE(delay.Copies());
    CHECK(delay.mix_buffers.back() == -1);
}

} // namespace AudioCore::Renderer
