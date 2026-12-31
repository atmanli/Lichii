// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "audio_core/common/common.h"
#include "audio_core/in/audio_in_system.h"
#include "audio_core/out/audio_out_system.h"
#include "audio_core/sink/null_sink.h"
#include "audio_core/sink/sink_stream.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace std::chrono_literals;
namespace AudioIn = AudioCore::AudioIn;
namespace AudioOut = AudioCore::AudioOut;
using AudioCore::Sink::SinkBuffer;
using AudioCore::Sink::StreamType;

/// Full volume while it lives, whatever the settings are.
class FullVolume {
public:
    FullVolume() {
        Settings::values.volume.SetValue(100);
        Settings::values.audio_muted.SetValue(false);
    }
    ~FullVolume() {
        Settings::values.volume.SetValue(volume);
        Settings::values.audio_muted.SetValue(muted);
    }
    FullVolume(const FullVolume&) = delete;
    FullVolume& operator=(const FullVolume&) = delete;

private:
    const u8 volume = Settings::values.volume.GetValue();
    const bool muted = Settings::values.audio_muted.GetValue();
};

/// A stream whose device is the test.
class TestStream final : public AudioCore::Sink::SinkStream {
public:
    TestStream(Core::System& system_, u32 system_channels_, u32 device_channels_,
               StreamType type_ = StreamType::Out)
        : SinkStream{system_, type_} {
        system_channels = system_channels_;
        device_channels = device_channels_;
        paused = false;
    }

    /// What the device gets for the samples of a buffer.
    std::vector<s16> Play(std::span<const s16> samples) {
        Queue(samples);
        return Take(samples.size() / system_channels);
    }

    void Queue(std::span<const s16> samples) {
        Queue(samples, samples.size() / system_channels);
    }

    /// Queue a buffer that is longer than its samples.
    void Queue(std::span<const s16> samples, u64 frames) {
        SinkBuffer buffer{.frames = frames, .frames_played = 0, .tag = 1, .consumed = false};
        AppendBuffer(buffer, samples);
    }

    std::vector<s16> Take(u64 frames) {
        std::vector<s16> output(frames * device_channels, Unwritten);
        ProcessAudioOutAndRender(output, frames);
        return output;
    }

    bool IsReady() const override {
        return true;
    }

    /// A sample that no test plays.
    static constexpr s16 Unwritten = 0x7a5a;
};

/// On the heap: a stream holds its whole queue, which is more than the main thread's stack on
/// Windows.
template <typename... Args>
std::unique_ptr<TestStream> MakeStream(Args&&... args) {
    return std::make_unique<TestStream>(std::forward<Args>(args)...);
}

class HiddenWindow final : public Core::Frontend::EmuWindow {
public:
    HiddenWindow() {
        UpdateCurrentFramebufferLayout(1280, 720);
    }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// The smallest program that loads.
std::vector<u8> EmptyNro() {
    std::vector<u8> nro(0x3000);
    const auto put = [&nro](size_t offset, u32 value) {
        std::memcpy(nro.data() + offset, &value, sizeof(value));
    };
    put(0x00, 0x14000000); // b #0
    std::memcpy(nro.data() + 0x10, "NRO0", 4);
    put(0x18, 0x3000);
    for (u32 segment = 0; segment < 3; ++segment) {
        put(0x20 + segment * 8, segment * 0x1000);
        put(0x24 + segment * 8, 0x1000);
    }
    return nro;
}

/// A loaded system with a null sink, whose program never runs, and memory of the program.
class Game {
public:
    static constexpr u64 HeapSize = 0x200000;

    /// The settings first, on their own: once they are, a failure below runs the destructor.
    Game() : Game{std::filesystem::path{"empty.nro"}} {
        Load();
    }
    ~Game() {
        if (event) {
            context->CloseEvent(event);
        }
        context.reset();
        if (loaded) {
            system.ShutdownMainProcess();
        }
        Settings::values.renderer_backend.SetValue(backend);
        Settings::values.sink_id.SetValue(sink_id);
    }

    Kernel::KProcess& Process() {
        return *system.ApplicationProcess();
    }
    Core::Memory::Memory& Memory() {
        return Process().GetMemory();
    }

private:
    explicit Game(const std::filesystem::path& name) : path{environment.Directory() / name} {
        Settings::values.use_multi_core.SetValue(true);
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    }

    void Load() {
        const auto nro = EmptyNro();
        std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                    static_cast<std::streamsize>(nro.size()));
        REQUIRE(system.Initialize());
        Service::AM::FrontendAppletParameters params{
            .applet_id = Service::AM::AppletId::Application,
            .applet_type = Service::AM::AppletType::Application,
        };
        REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
                Core::SystemResultStatus::Success);
        loaded = true;
        context.emplace(system, "audio-test");
        event = context->CreateEvent("audio-test");
        Kernel::KProcessAddress address{};
        REQUIRE(Process().GetPageTable().SetMaxHeapSize(HeapSize).IsSuccess());
        REQUIRE(Process().GetPageTable().SetHeapSize(&address, HeapSize).IsSuccess());
        heap = GetInteger(address);
    }

    const Settings::RendererBackend backend = Settings::values.renderer_backend.GetValue();
    const Settings::AudioEngine sink_id = Settings::values.sink_id.GetValue();
    const FullVolume full_volume;
    // It restores use_multi_core.
    ScopedSystemTestContext environment;
    const std::filesystem::path path;
    HiddenWindow window;
    bool loaded{};

public:
    Core::System system;
    std::optional<Service::KernelHelpers::ServiceContext> context;
    Kernel::KEvent* event{};
    u64 heap{};
};

struct Output {
    using System = AudioOut::System;
    using Parameter = AudioOut::AudioOutParameter;
    using Buffer = AudioOut::AudioOutBuffer;
};

struct Input {
    using System = AudioIn::System;
    using Parameter = AudioIn::AudioInParameter;
    using Buffer = AudioIn::AudioInBuffer;
};

/// A session of audio out or audio in.
template <typename Type>
class Session {
public:
    explicit Session(Game& game_, u16 channel_count)
        : game{game_}, audio{game.system, game.event, 0} {
        typename Type::Parameter params{};
        params.channel_count = channel_count;
        REQUIRE(audio.Initialize("", params, &game.Process(), 0) == ResultSuccess);
    }

    bool Append(u64 address, u64 size, u64 tag) {
        typename Type::Buffer buffer{};
        buffer.samples = address;
        buffer.capacity = size;
        buffer.size = size;
        return audio.AppendBuffer(buffer, tag);
    }

    /// The tags of the buffers that the session is done with, in order.
    std::vector<u64> Released() {
        std::array<u64, AudioCore::BufferCount> tags{};
        const u32 count = audio.GetReleasedBuffers(tags);
        return {tags.begin(), tags.begin() + count};
    }

    /// Waits for that many buffers to come back, as the audio manager and the game do.
    std::vector<u64> WaitReleased(size_t count) {
        std::vector<u64> tags;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (tags.size() < count && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
            audio.ReleaseBuffers();
            audio.RegisterBuffers();
            std::ranges::copy(Released(), std::back_inserter(tags));
        }
        return tags;
    }

    Game& game;
    typename Type::System audio;
};

} // namespace

TEST_CASE("An output stream only reads the samples it is given", "[audio_core][audio_sessions]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const FullVolume full_volume;
    std::vector<s16> samples(6 * 40);
    for (size_t i = 0; i < samples.size(); ++i) {
        samples[i] = static_cast<s16>(i * 7919);
    }
    samples[0] = (std::numeric_limits<s16>::min)();
    samples[1] = (std::numeric_limits<s16>::max)();
    const auto given = samples;

    // With nothing to change, the device gets the same samples.
    CHECK(MakeStream(system, 2, 2)->Play(samples) == given);
    CHECK(MakeStream(system, 6, 6)->Play(samples) == given);

    for (const f32 scale : {0.0f, 0.5f, 1.5f, -1.0f}) {
        INFO("volume " << scale);
        const auto stream = MakeStream(system, 2, 2);
        stream->SetSystemVolume(scale);
        auto expected = given;
        for (s16& sample : expected) {
            const f32 scaled = static_cast<f32>(sample) * scale;
            sample = static_cast<s16>(std::clamp(scaled, -32768.0f, 32767.0f));
        }
        CHECK(stream->Play(samples) == expected);
        CHECK(stream->Play(samples) == expected);
        CHECK(samples == given);
    }

    const auto upmix = MakeStream(system, 2, 6);
    const auto six = upmix->Play(samples);
    REQUIRE(six.size() == given.size() * 3);
    for (size_t i = 0; i < six.size(); ++i) {
        REQUIRE(six[i] == (i % 6 < 2 ? given[i / 6 * 2 + i % 6] : 0));
    }
    const auto downmix = MakeStream(system, 6, 2);
    const auto two = downmix->Play(samples);
    CHECK(downmix->Play(samples) == two);
    CHECK(samples == given);
}

TEST_CASE("An output stream leaves out an incomplete frame", "[audio_core][audio_sessions]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const FullVolume full_volume;
    for (const auto& [from, to] : {std::pair{2u, 2u}, {2u, 6u}, {6u, 2u}, {6u, 6u}}) {
        for (u32 extra = 0; extra < from; ++extra) {
            INFO(from << " to " << to << " channels, " << extra << " more samples");
            // The samples are the end of their memory.
            const std::vector<s16> samples(from + extra, 100);
            const std::vector<s16> whole(from, 100);
            const auto stream = MakeStream(system, from, to);
            CHECK(stream->Play(samples) == MakeStream(system, from, to)->Play(whole));
            CHECK_FALSE(stream->HasPendingAudio());
            CHECK(stream->Play(std::span{samples}.first(extra)).empty());
            CHECK_FALSE(stream->HasPendingAudio());
        }
    }
}

TEST_CASE("Audio streams keep the channels in order when they are full",
          "[audio_core][audio_sessions]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const FullVolume full_volume;
    constexpr u32 Frames = 4096;
    // The whole frames of six channels that a stream holds.
    constexpr u32 MaxFrames = 0x10000 / 6;
    struct Case {
        u32 from;
        u32 to;
        f32 scale;
    };
    const auto check = [](std::span<const s16> output, std::span<const s16> frame, u32 count) {
        u32 whole = 0;
        for (size_t i = 0; i < output.size(); i += frame.size()) {
            const auto samples = output.subspan(i, frame.size());
            if (std::ranges::all_of(samples, [](s16 v) { return v == 0; })) {
                continue; // No sample was left for this one.
            }
            REQUIRE(std::ranges::equal(samples, frame));
            ++whole;
        }
        CHECK(whole == count);
    };
    for (const auto& [from, to, scale] : {Case{6, 6, 1.0f}, Case{6, 6, 0.5f}, Case{2, 6, 1.0f}}) {
        INFO(from << " to " << to << " channels, volume " << scale);
        std::vector<s16> samples(size_t{Frames} * from);
        for (size_t i = 0; i < samples.size(); ++i) {
            samples[i] = static_cast<s16>((i % from + 1) * 100);
        }
        const auto single = MakeStream(system, from, to);
        single->SetSystemVolume(scale);
        const auto frame = single->Play(std::span{samples}.first(from));

        const auto stream = MakeStream(system, from, to);
        stream->SetSystemVolume(scale);
        for (u32 i = 0; i < 3; ++i) {
            stream->Queue(samples);
        }
        check(stream->Take(Frames), frame, Frames);
        stream->Queue(samples);
        // The last ones repeat the last frame that there was.
        check(stream->Take(3 * Frames), frame, 3 * Frames);
        CHECK_FALSE(stream->HasPendingAudio());
    }

    // What a microphone records while the game does not read it.
    std::vector<s16> recorded(size_t{3 * Frames} * 6);
    for (size_t i = 0; i < recorded.size(); ++i) {
        recorded[i] = static_cast<s16>((i % 6 + 1) * 100);
    }
    const auto input = MakeStream(system, 6, 6, StreamType::In);
    input->ProcessAudioIn(recorded, 3 * Frames);
    const auto frame = std::span{recorded}.first(6);
    check(input->ReleaseBuffer(size_t{Frames} * 6), frame, Frames);
    input->ProcessAudioIn(recorded, Frames);
    check(input->ReleaseBuffer(size_t{3 * Frames} * 6), frame, MaxFrames);
}

TEST_CASE("An output stream writes every frame when samples are missing",
          "[audio_core][audio_sessions]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const FullVolume full_volume;
    const auto make = [](u32 channels, u32 first, u32 count) {
        std::vector<s16> samples(size_t{count} * channels);
        for (size_t i = 0; i < samples.size(); ++i) {
            samples[i] = static_cast<s16>(first + i / channels + i % channels * 1000 + 1);
        }
        return samples;
    };
    // The frames of an output whose samples end at a frame, and what follows them.
    const auto check = [&](std::span<const s16> output, u32 channels, u32 first, u32 count,
                           bool is_silent) {
        const auto played = make(channels, first, count);
        REQUIRE(output.size() >= played.size());
        CHECK(std::ranges::equal(output.first(played.size()), played));
        const auto last = std::span{played}.last(channels);
        const auto rest = output.subspan(played.size());
        for (size_t i = 0; i < rest.size(); ++i) {
            REQUIRE(rest[i] == (is_silent ? 0 : last[i % channels]));
        }
    };

    SECTION("the ring was full") {
        constexpr u32 Frames = 4096;
        constexpr u32 MaxFrames = 0x10000 / 6;
        const auto stream = MakeStream(system, 6, 6);
        for (u32 i = 0; i < 3; ++i) {
            stream->Queue(make(6, i * Frames, Frames));
        }
        check(stream->Take(3 * Frames), 6, 0, MaxFrames, false);
        // The buffers count whole, so that the ones after them are released.
        const auto last = make(6, MaxFrames - 1, 1);
        CHECK(stream->Take(1) == last);
        CHECK(stream->GetExpectedPlayedSampleCount() ==
              3 * Frames + 5 * AudioCore::TargetSampleCount);
        // And the next one is played from its start.
        stream->Queue(make(6, 0, 240));
        check(stream->Take(480), 6, 0, 240, false);
    }
    SECTION("a buffer is longer than its samples") {
        const StreamType type = GENERATE(StreamType::Render, StreamType::Out, StreamType::Sysmix);
        const u32 channels = GENERATE(2u, 6u);
        CAPTURE(static_cast<u32>(type), channels);
        const bool is_silent = type == StreamType::Sysmix;
        const auto stream = MakeStream(system, channels, channels, type);
        stream->Queue(make(channels, 0, 100), 300);
        stream->Queue(make(channels, 100, 40));
        // The samples of the second buffer come with the first one, as they always have.
        check(stream->Take(240), channels, 0, 140, is_silent);
        const auto rest = stream->Take(240);
        const auto last = make(channels, 139, 1);
        for (size_t i = 0; i < rest.size(); ++i) {
            REQUIRE(rest[i] == (is_silent ? 0 : last[i % channels]));
        }
    }
}

TEST_CASE("Any volume gives samples in range", "[audio_core][audio_sessions]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const FullVolume full_volume;
    constexpr f32 Infinity = std::numeric_limits<f32>::infinity();
    constexpr f32 Max = (std::numeric_limits<f32>::max)();
    const std::array<s16, 6> samples{100, -100, 0, 0, 0, 0};
    for (const f32 scale : {Infinity, Max, 1e10f}) {
        for (const auto& [from, to] : {std::pair{2u, 2u}, {2u, 6u}, {6u, 2u}}) {
            INFO("volume " << scale << ", " << from << " to " << to << " channels");
            const auto stream = MakeStream(system, from, to);
            stream->SetSystemVolume(scale);
            stream->SetDeviceVolume(2.0f);
            const auto output = stream->Play(samples);
            CHECK(output[0] == 32767);
            CHECK(output[1] == -32768);
            CHECK(std::ranges::all_of(std::span{output}.subspan(2), [](s16 v) { return v == 0; }));
            // Infinity times silence.
            stream->SetDeviceVolume(0.0f);
            CHECK(std::ranges::all_of(stream->Play(samples), [](s16 v) { return v == 0; }));
        }
    }
}

TEMPLATE_TEST_CASE("Audio sessions keep their volume when given one that is not a number",
                   "[audio_core][audio_sessions]", Output, Input) {
    ScopedSystemTestContext environment;
    Core::System system;
    typename TestType::System audio{system, nullptr, 0};
    audio.SetVolume(0.25f);
    audio.SetVolume(std::numeric_limits<f32>::quiet_NaN());
    CHECK(audio.GetVolume() == 0.25f);
}

TEST_CASE("Audio out does not change the memory of the game", "[audio_core][audio_sessions]") {
    Game game;
    for (const u16 channels : {u16{2}, u16{6}}) {
        INFO(channels << " channels");
        // The last frame is not whole.
        std::vector<s16> samples(size_t{240} * channels + 1);
        for (size_t i = 0; i < samples.size(); ++i) {
            samples[i] = static_cast<s16>(1000 + i);
        }
        const u64 size = samples.size() * sizeof(s16);
        game.Memory().WriteBlock(game.heap, samples.data(), size);
        Session<Output> session{game, channels};
        session.audio.SetVolume(0.5f);
        REQUIRE(session.audio.Start() == ResultSuccess);
        for (u64 tag = 1; tag <= 3; ++tag) {
            REQUIRE(session.Append(game.heap, size, tag));
        }
        std::vector<s16> kept(samples.size());
        game.Memory().ReadBlock(game.heap, kept.data(), size);
        CHECK(kept == samples);
    }
}

/// Of two channels.
constexpr u64 FrameSize = 2 * sizeof(s16);

TEST_CASE("Audio out plays again after it was stopped", "[audio_core][audio_sessions]") {
    Game game;
    Session<Output> session{game, 2};
    constexpr u64 Size = 2400 * FrameSize; // 50 ms
    game.system.Run();
    u64 tag = 0;
    for (u32 round = 0; round < 3; ++round) {
        INFO("round " << round);
        REQUIRE(session.audio.Start() == ResultSuccess);
        // As a new stream counts: with the five blocks of latency that are always added.
        CHECK(session.audio.GetPlayedSampleCount() >= 5 * AudioCore::TargetSampleCount);
        std::vector<u64> tags;
        for (u32 i = 0; i < 4; ++i) {
            tags.push_back(++tag);
            REQUIRE(session.Append(game.heap, Size, tag));
        }
        CHECK(session.WaitReleased(4) == tags);
        const u64 played = session.audio.GetPlayedSampleCount();
        CHECK(played >= 4 * 2400);
        CHECK(played <= 4 * 2400 + 5 * AudioCore::TargetSampleCount);
        REQUIRE(session.audio.Stop() == ResultSuccess);
        // Stopped, the game still sees what was played.
        CHECK(session.audio.GetPlayedSampleCount() == played);
    }
    game.system.Pause();
}

TEMPLATE_TEST_CASE("Audio sessions count from zero after they are stopped",
                   "[audio_core][audio_sessions]", Output, Input) {
    Game game;
    Session<TestType> session{game, 2};
    // A null sink that plays nothing counts the latency alone: 1200 frames. So of these buffers
    // only the first one after each start can come back.
    constexpr u64 Size = 1000 * FrameSize;
    using Tags = std::vector<u64>;
    REQUIRE(session.audio.Start() == ResultSuccess);
    for (u64 tag = 1; tag <= 6; ++tag) {
        REQUIRE(session.Append(game.heap, Size, tag));
    }
    session.audio.ReleaseBuffers();
    CHECK(session.Released() == Tags{1});
    // Four of them are with the stream, and come back when it stops. The last one still waits.
    session.audio.ReleaseBuffers();
    CHECK(session.Released().empty());
    REQUIRE(session.audio.Stop() == ResultSuccess);
    CHECK(session.Released() == Tags{2, 3, 4});
    CHECK(session.audio.GetBufferCount() == 2);

    // One more, while it is stopped.
    REQUIRE(session.Append(game.heap, Size, 7));
    CHECK(session.audio.GetBufferCount() == 3);
    REQUIRE(session.audio.Start() == ResultSuccess);
    session.audio.ReleaseBuffers();
    CHECK(session.Released() == Tags{5});
    REQUIRE(session.audio.Stop() == ResultSuccess);
    CHECK(session.Released() == Tags{6, 7});

    // With nothing left, and with the ring full.
    for (u64 tag = 8; tag < 8 + AudioCore::BufferCount; ++tag) {
        REQUIRE(session.Append(game.heap, Size, tag));
    }
    CHECK_FALSE(session.Append(game.heap, Size, 100));
    REQUIRE(session.audio.Start() == ResultSuccess);
    session.audio.ReleaseBuffers();
    CHECK(session.Released() == Tags{8});
    REQUIRE(session.audio.Stop() == ResultSuccess);
    CHECK(session.Released() == Tags{9, 10, 11});
    REQUIRE(session.audio.Start() == ResultSuccess);
    session.audio.ReleaseBuffers();
    CHECK(session.Released() == Tags{12});
}

TEMPLATE_TEST_CASE("Audio sessions release the right buffers after a flush",
                   "[audio_core][audio_sessions]", Output, Input) {
    Game game;
    using Tags = std::vector<u64>;
    for (const u64 pending : {4, 5, 6, 32}) {
        INFO(pending << " buffers flushed");
        Session<TestType> session{game, 2};
        REQUIRE(session.audio.Start() == ResultSuccess);
        Tags flushed;
        for (u64 tag = 1; tag <= pending; ++tag) {
            // So short that the stream's count is past the end of all of them.
            REQUIRE(session.Append(game.heap, 0x80, tag));
            flushed.push_back(tag);
        }
        if constexpr (std::is_same_v<TestType, Output>) {
            REQUIRE(session.audio.FlushAudioOutBuffers());
        } else {
            REQUIRE(session.audio.FlushAudioInBuffers());
        }
        CHECK(session.audio.GetBufferCount() == 0);
        CHECK(session.Released() == flushed);

        // They end long after the stream's count, so none can come back yet.
        for (u64 tag = 101; tag <= 104; ++tag) {
            REQUIRE(session.Append(game.heap, 0x10000, tag));
        }
        session.audio.ReleaseBuffers();
        CHECK(session.Released().empty());
        CHECK(session.audio.GetBufferCount() == 4);
        // What audio in captured, silence here, goes to each of them when it stops.
        const u64 last = game.heap + 0x100000;
        game.Memory().Write32(last, 0x12345678);
        REQUIRE(session.Append(last, sizeof(u32), 105));
        REQUIRE(session.audio.Stop() == ResultSuccess);
        CHECK(session.Released() == Tags{101, 102, 103, 104});
        REQUIRE(session.audio.Start() == ResultSuccess);
        REQUIRE(session.audio.Stop() == ResultSuccess);
        CHECK(session.Released() == Tags{105});
        CHECK(game.Memory().Read32(last) == (std::is_same_v<TestType, Input> ? 0 : 0x12345678));
    }
}

TEMPLATE_TEST_CASE("Audio sessions do not count the buffers that a flush kept from the stream",
                   "[audio_core][audio_sessions]", Output, Input) {
    Game game;
    Session<TestType> session{game, 2};
    REQUIRE(session.audio.Start() == ResultSuccess);
    // Four of them are with the stream, up to frame 800.
    for (u64 tag = 1; tag <= 6; ++tag) {
        REQUIRE(session.Append(game.heap, 200 * FrameSize, tag));
    }
    if constexpr (std::is_same_v<TestType, Output>) {
        REQUIRE(session.audio.FlushAudioOutBuffers());
    } else {
        REQUIRE(session.audio.FlushAudioInBuffers());
    }
    CHECK(session.Released().size() == 6);
    // The stream counts 1200 frames: these end at 1200 and 1201.
    REQUIRE(session.Append(game.heap, 400 * FrameSize, 7));
    REQUIRE(session.Append(game.heap, FrameSize, 8));
    session.audio.ReleaseBuffers();
    CHECK(session.Released() == std::vector<u64>{7});
    CHECK(session.audio.GetBufferCount() == 1);
}

TEMPLATE_TEST_CASE("Audio sessions go on after a flush", "[audio_core][audio_sessions]", Output,
                   Input) {
    // The stream only gets the first four of the flushed ones.
    const auto [frames, flushed, added] =
        GENERATE(table<u64, u64, u64>({{2400, 6, 2}, {1024, 32, 16}}));
    INFO(flushed << " buffers of " << frames << " frames flushed, then " << added);
    Game game;
    game.system.Run();
    Session<TestType> session{game, 2};
    REQUIRE(session.audio.Start() == ResultSuccess);
    // The second time, the ring of buffers does not start at its first slot.
    for (u32 round = 0; round < 2; ++round) {
        INFO("round " << round);
        for (u64 tag = 1; tag <= flushed; ++tag) {
            REQUIRE(session.Append(game.heap, frames * FrameSize, tag));
        }
        if constexpr (std::is_same_v<TestType, Output>) {
            REQUIRE(session.audio.FlushAudioOutBuffers());
        } else {
            REQUIRE(session.audio.FlushAudioInBuffers());
        }
        REQUIRE(session.Released().size() == flushed);
        std::vector<u64> tags;
        for (u64 tag = 101; tag <= 100 + added; ++tag) {
            REQUIRE(session.Append(game.heap, frames * FrameSize, tag));
            tags.push_back(tag);
        }
        REQUIRE(session.WaitReleased(added) == tags);
    }
    game.system.Pause();
}

TEST_CASE("The null sink records silence in real time", "[audio_core][audio_sessions]") {
    Game game;
    game.system.Run();
    AudioCore::Sink::NullSink sink{"auto"};
    auto* const closed = sink.AcquireSinkStream(game.system, 2, "closed", StreamType::In);
    auto* const stream = sink.AcquireSinkStream(game.system, 6, "stream", StreamType::In);
    REQUIRE(closed->IsReady());
    REQUIRE(stream->IsReady());
    closed->Start();
    stream->Start();
    const auto wait = [stream](u64 frames) {
        const u64 end = stream->GetExpectedPlayedSampleCount() + frames;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (stream->GetExpectedPlayedSampleCount() < end &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        return stream->GetExpectedPlayedSampleCount() >= end;
    };
    CHECK(wait(2400));
    CHECK(closed->HasPendingAudio());
    CHECK(stream->HasPendingAudio());
    CHECK(stream->ReleaseBuffer(6 * 240) == std::vector<s16>(6 * 240));

    // The other one goes on.
    sink.CloseStream(closed);
    CHECK(wait(2400));
    sink.CloseStreams();
    game.system.Pause();
}

TEMPLATE_TEST_CASE("Audio sessions take buffers of any size", "[audio_core][audio_sessions]",
                   Output, Input) {
    Game game;
    constexpr u32 Kept = 0x12345678;
    const u64 end = game.heap + Game::HeapSize;
    // Longer than what a stream holds, than the memory, and than any memory.
    for (const u64 size : {u64{0x100000}, u64{0x100001}, u64{1} << 32, u64{0x3fffffff000},
                           u64{0xfffffffffffffff0}, (std::numeric_limits<u64>::max)()}) {
        INFO("size " << size);
        const u64 address = end - 0x180000;
        game.Memory().Write32(address, Kept);
        game.Memory().Write32(address + 0xffffc, Kept);
        game.Memory().Write32(address + 0x100000, Kept);
        game.Memory().Write32(address - 4, Kept);
        Session<TestType> session{game, 2};
        REQUIRE(session.audio.Start() == ResultSuccess);
        REQUIRE(session.Append(address, size, 1));
        CHECK(session.audio.GetBufferCount() == 1);
        REQUIRE(session.audio.Stop() == ResultSuccess);
        CHECK(session.Released() == std::vector<u64>{1});

        // Audio in gives silence for all that was not captured, as far as there is memory.
        constexpr bool is_silent = std::is_same_v<TestType, Input>;
        CHECK(game.Memory().Read32(address) == (is_silent ? 0 : Kept));
        CHECK(game.Memory().Read32(address + 0xffffc) == (is_silent ? 0 : Kept));
        CHECK(game.Memory().Read32(address - 4) == Kept);
        if (size == 0x100000) {
            CHECK(game.Memory().Read32(address + 0x100000) == Kept);
        }
    }
}

TEST_CASE("A buffer of audio out that is longer than the stream holds comes back",
          "[audio_core][audio_sessions]") {
    Game game;
    Session<Output> session{game, 2};
    game.system.Run();
    REQUIRE(session.audio.Start() == ResultSuccess);
    REQUIRE(session.Append(game.heap, 40000 * FrameSize, 1));
    REQUIRE(session.Append(game.heap, 240 * FrameSize, 2));
    CHECK(session.WaitReleased(2) == std::vector<u64>{1, 2});
    game.system.Pause();
}
