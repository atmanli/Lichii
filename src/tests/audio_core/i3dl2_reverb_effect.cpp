// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/effect/i3dl2.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/memory/pool_mapper.h"

namespace AudioCore::Renderer {
namespace {

using ParameterState = EffectInfoBase::ParameterState;

constexpr u32 SampleCount = 240;

struct I3dl2 {
    explicit I3dl2(u16 channels) {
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
        parameter.sample_rate = 48'000;
        parameter.room_HF_gain = -600.0f;
        parameter.reference_HF = 5000.0f;
        parameter.late_reverb_decay_time = 1.5f;
        parameter.late_reverb_HF_decay_ratio = 0.5f;
        parameter.late_reverb_diffusion = 100.0f;
        parameter.reflection_delay = 0.01f;
        parameter.late_reverb_delay_time = 0.02f;
        parameter.late_reverb_density = 100.0f;
    }

    ~I3dl2() {
        // The effect keeps its state as bytes, and does not free what the lines hold.
        if (!State().early_delay_line.buffer.empty()) {
            std::destroy_at(&State());
        }
    }

    /// What the renderer does with the game's parameters.
    void Update(ParameterState state) {
        parameter.state = state;
        EffectInfoBase::InParameterVersion2 in{};
        in.type = EffectInfoBase::Type::I3dl2Reverb;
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
        commands.GenerateI3dl2ReverbCommand(0, effect, 0);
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

    I3dl2ReverbInfo::State& State() {
        return *reinterpret_cast<I3dl2ReverbInfo::State*>(effect.GetStateBuffer());
    }

    I3dl2ReverbInfo effect;
    I3dl2ReverbInfo::ParameterVersion1 parameter{};
    bool enabled = true;
    BehaviorInfo behavior;
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    MemoryPoolInfo* command_pool = &pool;
    CommandProcessingTimeEstimatorVersion5 time_estimator{SampleCount, 2};
    alignas(0x40) std::array<u8, 0x400> command_list{};
    std::vector<s32> mix_buffers = std::vector<s32>(2 * MaxChannels * SampleCount);
    ADSP::AudioRenderer::CommandListProcessor processor;
};

/// The taps and the inputs and outputs of the lines are inside their buffers.
void CheckDelays(I3dl2& reverb) {
    auto& state = reverb.State();
    for (const s32 tap : state.early_tap_steps) {
        REQUIRE(tap >= 0);
        REQUIRE(tap <= state.early_delay_line.max_delay);
    }
    REQUIRE(state.early_to_late_taps >= 0);
    REQUIRE(state.early_to_late_taps <= state.early_delay_line.max_delay);
    const auto check_line = [](auto& line) {
        REQUIRE(line.max_delay > 0);
        REQUIRE(line.input >= line.buffer.data());
        REQUIRE(line.input < line.buffer.data() + line.buffer.size());
        REQUIRE(line.output >= line.buffer.data());
        REQUIRE(line.output < line.buffer.data() + line.buffer.size());
    };
    check_line(state.early_delay_line);
    check_line(state.center_delay_line);
    std::ranges::for_each(state.fdn_delay_lines, check_line);
    std::ranges::for_each(state.decay_delay_lines0, check_line);
    std::ranges::for_each(state.decay_delay_lines1, check_line);
}

constexpr f32 Infinity = std::numeric_limits<f32>::infinity();
constexpr f32 NaN = std::numeric_limits<f32>::quiet_NaN();

} // namespace

TEST_CASE("I3DL2 reverb delays stay inside their lines", "[audio_core][i3dl2_reverb]") {
    const f32 reflection_delay = GENERATE(-Infinity, -0.001f, 0.0f, 0.4f, 0.5f, 6e4f, Infinity);
    const f32 late_delay = GENERATE(-Infinity, -0.1f, 0.0f, 0.1f, 0.4f, 1.0f, 6e4f, Infinity);
    const f32 density = GENERATE(-Infinity, -1.0f, 0.0f, 50.0f, 100.0f, 101.0f, 2.7e7f, Infinity);
    const u32 sample_rate = GENERATE(1000, 32'000, 48'000);
    CAPTURE(reflection_delay, late_delay, density, sample_rate);

    I3dl2 reverb{6};
    reverb.parameter.sample_rate = sample_rate;
    reverb.parameter.reflection_delay = reflection_delay;
    reverb.parameter.late_reverb_delay_time = late_delay;
    reverb.parameter.late_reverb_density = density;
    reverb.Update(ParameterState::Initialized);
    reverb.Render();
    CheckDelays(reverb);
    // The lines keep the size of the first sample rate.
    for (const u32 next_rate : {1000u, 48'000u, sample_rate}) {
        reverb.parameter.sample_rate = next_rate;
        reverb.parameter.channel_count = next_rate == 1000 ? 2 : 6;
        reverb.Update(ParameterState::Updating);
        for (u32 i = 0; i < 5; ++i) {
            reverb.Render();
            CheckDelays(reverb);
        }
    }
}

TEST_CASE("An I3DL2 reverb limits its delays and density", "[audio_core][i3dl2_reverb]") {
    const auto [value, limit, density_limit] =
        GENERATE(table<f32, f32, f32>({{-0.001f, 0.0f, 0.0f},
                                       {-Infinity, 0.0f, 0.0f},
                                       {150.0f, 0.4f, 100.0f},
                                       {Infinity, 0.4f, 100.0f}}));
    const u32 field = GENERATE(range(0u, 3u));
    const u32 sample_rate = GENERATE(32'000, 48'000);
    CAPTURE(value, field, sample_rate);

    // The same as a reverb with the limit, also when an update brings the value.
    const auto set = [field](I3dl2& reverb, f32 delay, f32 density) {
        if (field == 0) {
            reverb.parameter.reflection_delay = delay;
        } else if (field == 1) {
            reverb.parameter.late_reverb_delay_time = delay;
        } else {
            reverb.parameter.late_reverb_density = density;
        }
    };
    I3dl2 reverb{2};
    I3dl2 other{2};
    reverb.parameter.sample_rate = other.parameter.sample_rate = sample_rate;
    reverb.parameter.late_reverb_density = other.parameter.late_reverb_density = 50.0f;
    reverb.Update(ParameterState::Initialized);
    other.Update(ParameterState::Initialized);
    reverb.Render();
    other.Render();
    set(reverb, value, value);
    set(other, limit, density_limit);
    reverb.Update(ParameterState::Updating);
    other.Update(ParameterState::Updating);
    reverb.Render();
    other.Render();
    CheckDelays(reverb);
    const auto& state = reverb.State();
    CHECK(state.early_to_late_taps == other.State().early_to_late_taps);
    for (u32 i = 0; i < I3dl2ReverbInfo::MaxDelayLines; ++i) {
        CHECK(state.fdn_delay_lines[i].delay == other.State().fdn_delay_lines[i].delay);
        if (field == 2 && density_limit == 100.0f) {
            CHECK(state.fdn_delay_lines[i].delay == state.fdn_delay_lines[i].max_delay);
        }
    }
    if (value < 0.0f) {
        CHECK(state.early_tap_steps == other.State().early_tap_steps);
    }
    if (value == Infinity && field < 2) {
        for (const s32 tap : state.early_tap_steps) {
            CHECK(tap == state.early_delay_line.max_delay);
        }
    }
}

TEST_CASE("An I3DL2 reverb copies its input while its parameters are not valid",
          "[audio_core][i3dl2_reverb]") {
    const u16 channels = GENERATE(1, 2, 4, 6);
    const u32 field = GENERATE(range(0u, 9u));
    CAPTURE(channels, field);

    I3dl2 reverb{channels};
    const auto valid = reverb.parameter;
    auto invalid = valid;
    switch (field) {
    case 0:
        invalid.sample_rate = GENERATE(0, 1, 999);
        break;
    case 1:
        invalid.sample_rate = GENERATE(48'001, 96'000, -1);
        break;
    case 2:
        invalid.reflection_delay = NaN;
        break;
    case 3:
        invalid.late_reverb_delay_time = NaN;
        break;
    case 4:
        invalid.late_reverb_density = NaN;
        break;
    case 5:
        invalid.late_reverb_decay_time = GENERATE(0.0f, -1.0f, NaN);
        break;
    case 6:
        invalid.late_reverb_HF_decay_ratio = NaN;
        break;
    case 7:
        invalid.reference_HF = GENERATE(0.0f, -1.0f, 1e37f, Infinity, NaN);
        break;
    case 8:
        invalid.room_HF_gain = NaN;
        break;
    }

    // From the start: the first valid ones make the reverb.
    reverb.parameter = invalid;
    reverb.Update(ParameterState::Initialized);
    CHECK(reverb.Copies());
    CHECK(reverb.Copies());
    reverb.Update(ParameterState::Updating);
    CHECK(reverb.Copies());
    reverb.parameter = valid;
    reverb.Update(ParameterState::Updating);
    CHECK_FALSE(reverb.Copies());
    CheckDelays(reverb);

    // In an update: the reverb goes on with the next valid ones.
    reverb.parameter = invalid;
    reverb.Update(ParameterState::Updating);
    CHECK(reverb.Copies());
    CHECK(reverb.Copies());
    CheckDelays(reverb);
    reverb.parameter = valid;
    reverb.Update(ParameterState::Updating);
    CHECK_FALSE(reverb.Copies());
    CheckDelays(reverb);
}

TEST_CASE("An I3DL2 reverb that was new while disabled works once enabled",
          "[audio_core][i3dl2_reverb]") {
    const ParameterState state = GENERATE(ParameterState::Updating, ParameterState::Updated);
    I3dl2 reverb{2};
    reverb.enabled = false;
    reverb.Update(ParameterState::Initialized);
    CHECK(reverb.Copies());
    reverb.enabled = true;
    reverb.Update(state);
    CHECK_FALSE(reverb.Copies());
    CheckDelays(reverb);
}

TEST_CASE("An I3DL2 reverb starts without what the last one in its place left",
          "[audio_core][i3dl2_reverb]") {
    const bool was_disabled = GENERATE(false, true);
    CAPTURE(was_disabled);
    I3dl2 reverb{2};
    const auto valid = reverb.parameter;
    reverb.Update(ParameterState::Initialized);
    for (u32 i = 0; i < 40; ++i) {
        CHECK_FALSE(reverb.Copies());
    }

    // A new one, that cannot start yet.
    if (was_disabled) {
        reverb.enabled = false;
    } else {
        reverb.parameter.sample_rate = 0;
    }
    reverb.Update(ParameterState::Initialized);
    CHECK(reverb.Copies());
    reverb.enabled = true;
    reverb.parameter = valid;
    reverb.Update(ParameterState::Updating);

    I3dl2 other{2};
    other.Update(ParameterState::Initialized);
    for (u32 i = 0; i < 40; ++i) {
        CHECK_FALSE(reverb.Copies());
        CHECK_FALSE(other.Copies());
        REQUIRE(reverb.mix_buffers == other.mix_buffers);
    }
}

TEST_CASE("An I3DL2 reverb without a state does nothing", "[audio_core][i3dl2_reverb]") {
    I3dl2 reverb{2};
    reverb.enabled = GENERATE(false, true);
    reverb.Update(ParameterState::Initialized);
    // Nothing is mapped, so the command gets no state.
    MemoryPoolInfo empty_pool{MemoryPoolInfo::Location::DSP};
    reverb.command_pool = &empty_pool;
    CHECK_FALSE(reverb.Copies());
    CHECK(reverb.mix_buffers.back() == -1);
}

} // namespace AudioCore::Renderer
