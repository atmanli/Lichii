// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "audio_core/common/common.h"
#include "audio_core/sink/cubeb_sink.h"
#include "audio_core/sink/sink_stream.h"
#include "common/logging.h"
#include "common/polyfill_thread.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "core/core.h"

#ifdef _WIN32
#include <objbase.h>
#undef CreateEvent
#endif

namespace AudioCore::Sink {
/**
 * Cubeb sink stream, responsible for sinking samples to hardware.
 *
 * The host device can disappear under a running stream: a DisplayPort or HDMI monitor that goes
 * to sleep takes its audio endpoint with it, and a USB or Bluetooth headset can be switched off.
 * Cubeb then stops the stream and reports CUBEB_STATE_ERROR, and a stream that is never reopened
 * stays silent until the game is restarted. So an error, or a stream that should be running but
 * whose data callback has gone quiet, makes a recovery thread open a fresh cubeb stream with the
 * same parameters (retrying until a device is there again) and swap it in. The stream object, its
 * queued buffers and IsReady() stay the same for the audio systems that hold it.
 */
class CubebSinkStream final : public SinkStream {
public:
    /**
     * Create a new sink stream.
     *
     * @param ctx_             - Cubeb context to create this stream with.
     * @param device_channels_ - Number of channels supported by the hardware.
     * @param system_channels_ - Number of channels the audio systems expect.
     * @param output_device_   - Cubeb output device id.
     * @param input_device_    - Cubeb input device id.
     * @param name_            - Name of this stream.
     * @param type_            - Type of this stream.
     * @param system_          - Core system.
     */
    CubebSinkStream(cubeb* ctx_, u32 device_channels_, u32 system_channels_,
                    cubeb_devid output_device_, cubeb_devid input_device_,
                    const std::string& name_, StreamType type_, Core::System& system_)
        : SinkStream(system_, type_), ctx{ctx_}, output_device{output_device_},
          input_device{input_device_} {
#ifdef _WIN32
        com_init_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
        name = name_;
        device_channels = device_channels_;
        system_channels = system_channels_;

        if (!ctx) {
            return;
        }

        params.rate = TargetSampleRate;
        params.channels = device_channels;
        params.format = CUBEB_SAMPLE_S16LE;
        params.prefs = CUBEB_STREAM_PREF_NONE;
        switch (params.channels) {
        case 1:
            params.layout = CUBEB_LAYOUT_MONO;
            break;
        case 2:
            params.layout = CUBEB_LAYOUT_STEREO;
            break;
        case 6:
            params.layout = CUBEB_LAYOUT_3F2_LFE;
            break;
        }

        const auto latency_error = cubeb_get_min_latency(ctx, &params, &minimum_latency);
        if (latency_error != CUBEB_OK) {
            LOG_CRITICAL(Audio_Sink, "Error getting minimum latency, error: {}", latency_error);
            minimum_latency = TargetSampleCount * 2;
        }

        minimum_latency = (std::max)(minimum_latency, TargetSampleCount * 2);

        LOG_INFO(Service_Audio,
                 "Opening cubeb stream {} type {} with: rate {} channels {} (system channels {}) "
                 "latency {}",
                 name, type, params.rate, params.channels, system_channels, minimum_latency);

        cubeb_stream* backend{};
        const auto init_error = InitBackend(&backend, output_device, input_device);
        if (init_error != CUBEB_OK) {
            LOG_CRITICAL(Audio_Sink, "Error initializing cubeb stream, error: {}", init_error);
            return;
        }
        stream_backend.store(backend);
        last_callback_ns.store(NowNs());

        recovery_thread =
            std::jthread([this](std::stop_token stop_token) { RecoveryLoop(stop_token); });
    }

    /**
     * Destroy the sink stream.
     */
    ~CubebSinkStream() override {
        LOG_DEBUG(Service_Audio, "Destructing cubeb stream {}", name);

        // The recovery thread swaps the backend, so it must be gone before the backend is.
        if (recovery_thread.joinable()) {
            recovery_thread.request_stop();
            recovery_cv.notify_all();
            recovery_thread.join();
        }

        if (ctx) {
            Finalize();
        }

#ifdef _WIN32
        if (SUCCEEDED(com_init_result)) {
            CoUninitialize();
        }
#endif
    }

    /**
     * Finalize the sink stream.
     */
    void Finalize() override {
        std::scoped_lock lk{backend_mutex};
        auto* backend = stream_backend.load();
        if (!backend) {
            return;
        }
        StopLocked();
        cubeb_stream_destroy(backend);
        stream_backend.store(nullptr);
    }

    bool IsReady() const override {
        return stream_backend.load() != nullptr && !failed;
    }

    /**
     * Start the sink stream.
     *
     * @param resume - Set to true if this is resuming the stream a previously-active stream.
     *                 Default false.
     */
    void Start(bool resume = false) override {
        std::scoped_lock lk{backend_mutex};
        if (!IsReady() || !paused) {
            return;
        }

        last_callback_ns.store(NowNs());
        if (cubeb_stream_start(stream_backend.load()) != CUBEB_OK) {
            // Usually the device went away while the stream was stopped. Count the stream as
            // running and let the recovery thread open it on whatever device is there now.
            LOG_WARNING(Audio_Sink, "Error starting cubeb stream {}, reopening it", name);
            paused = false;
            RequestReopen();
            return;
        }
        paused = false;
    }

    /**
     * Stop the sink stream.
     */
    void Stop() override {
        std::scoped_lock lk{backend_mutex};
        StopLocked();
    }

private:
    static s64 NowNs() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    int InitBackend(cubeb_stream** out, cubeb_devid out_device, cubeb_devid in_device) {
        if (type == StreamType::In) {
            return cubeb_stream_init(ctx, out, name.c_str(), in_device, &params, out_device,
                                     nullptr, minimum_latency, &CubebSinkStream::DataCallback,
                                     &CubebSinkStream::StateCallback, this);
        }
        return cubeb_stream_init(ctx, out, name.c_str(), in_device, nullptr, out_device, &params,
                                 minimum_latency, &CubebSinkStream::DataCallback,
                                 &CubebSinkStream::StateCallback, this);
    }

    /// Stop the backend. Caller holds backend_mutex.
    void StopLocked() {
        auto* backend = stream_backend.load();
        if (!backend || paused) {
            return;
        }

        SignalPause();
        if (cubeb_stream_stop(backend) != CUBEB_OK) {
            // A backend whose device is gone may refuse to stop; it is not producing audio either
            // way, and the next Start() reopens it if needed.
            LOG_WARNING(Audio_Sink, "Error stopping cubeb stream {}", name);
        }
    }

    void RequestReopen() {
        {
            std::scoped_lock lk{recovery_mutex};
            reopen_requested = true;
        }
        recovery_cv.notify_all();
    }

    /**
     * Open a fresh backend and swap it in for the dead one. A device chosen by name in the
     * settings may have a new id once it returns, so after the first failures fall back to the
     * default device, which cubeb follows by itself when Windows changes it.
     */
    bool Reopen(u32 attempt) {
        std::scoped_lock lk{backend_mutex};
        if (system.IsShuttingDown()) {
            return true;
        }

        cubeb_stream* fresh{};
        int result = CUBEB_ERROR;
        const bool chosen_device = type == StreamType::In ? input_device != nullptr
                                                          : output_device != nullptr;
        if (chosen_device && attempt < 3) {
            result = InitBackend(&fresh, output_device, input_device);
        }
        if (result != CUBEB_OK) {
            fresh = nullptr;
            result = InitBackend(&fresh, nullptr, nullptr);
        }
        if (result != CUBEB_OK) {
            if (attempt == 0 || attempt % 30 == 0) {
                LOG_WARNING(Audio_Sink,
                            "Cubeb stream {}: no audio device to reopen on yet (error {}, try {})",
                            name, result, attempt + 1);
            }
            return false;
        }

        const bool should_run = !paused;
        last_callback_ns.store(NowNs());
        if (should_run && cubeb_stream_start(fresh) != CUBEB_OK) {
            cubeb_stream_destroy(fresh);
            if (attempt == 0 || attempt % 30 == 0) {
                LOG_WARNING(Audio_Sink, "Cubeb stream {}: reopened stream would not start (try {})",
                            name, attempt + 1);
            }
            return false;
        }

        auto* old = stream_backend.exchange(fresh);
        if (old) {
            cubeb_stream_stop(old);
            cubeb_stream_destroy(old);
        }
        ++reopen_count;
        LOG_INFO(Audio_Sink, "Cubeb stream {} reopened after its device was lost (reopen #{}, {})",
                 name, reopen_count, should_run ? "playing" : "stopped");
        return true;
    }

    /**
     * Reopens the backend after a cubeb error, and watches for a running backend whose data
     * callback has gone quiet without one (seen as a device that vanished with no error).
     */
    void RecoveryLoop(std::stop_token stop_token) {
        Common::SetCurrentThreadName("CubebRecovery");
#ifdef _WIN32
        const auto thread_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
        constexpr auto Tick = std::chrono::seconds{1};
        constexpr s64 QuietLimitNs = 3'000'000'000;
        s64 last_tick_ns = NowNs();

        while (!stop_token.stop_requested()) {
            bool reopen{};
            {
                std::unique_lock lk{recovery_mutex};
                recovery_cv.wait_for(lk, stop_token, Tick, [this] { return reopen_requested; });
                reopen = reopen_requested;
                reopen_requested = false;
            }
            if (stop_token.stop_requested()) {
                break;
            }

            const s64 now = NowNs();
            if (now - last_tick_ns > 2 * QuietLimitNs / 3) {
                // This thread itself was held up (the whole process suspended, or the machine
                // asleep), so the callback's silence says nothing about the device yet.
                last_callback_ns.store(now);
            }
            last_tick_ns = now;

            if (!reopen && !paused && stream_backend.load() != nullptr &&
                now - last_callback_ns.load() > QuietLimitNs && !system.IsShuttingDown()) {
                LOG_WARNING(Audio_Sink,
                            "Cubeb stream {}: no audio callback for {} ms while playing, "
                            "reopening it",
                            name, (now - last_callback_ns.load()) / 1'000'000);
                reopen = true;
            }
            if (!reopen) {
                continue;
            }

            // Give Windows a moment to settle the device change before the first try, then
            // retry every two seconds for as long as it takes (a monitor can sleep all night).
            for (u32 attempt = 0; !stop_token.stop_requested(); ++attempt) {
                std::unique_lock lk{recovery_mutex};
                recovery_cv.wait_for(lk, stop_token,
                                     attempt == 0 ? std::chrono::milliseconds{500}
                                                  : std::chrono::milliseconds{2000},
                                     [] { return false; });
                lk.unlock();
                if (stop_token.stop_requested()) {
                    break;
                }
                if (Reopen(attempt)) {
                    // Errors raised while this loop ran were about the backend just replaced.
                    std::scoped_lock done{recovery_mutex};
                    reopen_requested = false;
                    break;
                }
            }
            last_tick_ns = NowNs();
        }
#ifdef _WIN32
        if (SUCCEEDED(thread_com)) {
            CoUninitialize();
        }
#endif
    }

    /**
     * Main callback from Cubeb. Either expects samples from us (audio render/audio out), or will
     * provide samples to be copied (audio in).
     *
     * @param stream      - Cubeb-specific data about the stream.
     * @param user_data   - Custom data pointer passed along, points to a CubebSinkStream.
     * @param in_buff     - Input buffer to be used if the stream is an input type.
     * @param out_buff    - Output buffer to be used if the stream is an output type.
     * @param num_frames_ - Number of frames of audio in the buffers. Note: Not number of samples.
     */
    static long DataCallback([[maybe_unused]] cubeb_stream* stream, void* user_data,
                             [[maybe_unused]] const void* in_buff, void* out_buff,
                             long num_frames_) {
        auto* impl = static_cast<CubebSinkStream*>(user_data);
        if (!impl) {
            return -1;
        }
        impl->last_callback_ns.store(NowNs(), std::memory_order_relaxed);

        const std::size_t num_channels = impl->GetDeviceChannels();
        const std::size_t frame_size = num_channels;
        const std::size_t num_frames{static_cast<size_t>(num_frames_)};

        if (impl->type == StreamType::In) {
            std::span<const s16> input_buffer{reinterpret_cast<const s16*>(in_buff),
                                              num_frames * frame_size};
            impl->ProcessAudioIn(input_buffer, num_frames);
        } else {
            std::span<s16> output_buffer{reinterpret_cast<s16*>(out_buff), num_frames * frame_size};
            impl->ProcessAudioOutAndRender(output_buffer, num_frames);
        }

        return num_frames_;
    }

    /**
     * Cubeb callback for when the stream's state changes. An error means cubeb has stopped the
     * stream, normally because its device disappeared; ask the recovery thread to reopen it.
     *
     * @param stream      - Cubeb-specific data about the stream.
     * @param user_data   - Custom data pointer passed along, points to a CubebSinkStream.
     * @param state       - New state of the device.
     */
    static void StateCallback(cubeb_stream* stream, void* user_data, cubeb_state state) {
        auto* impl = static_cast<CubebSinkStream*>(user_data);
        if (state != CUBEB_STATE_ERROR || !impl || stream != impl->stream_backend.load()) {
            return;
        }
        LOG_WARNING(Audio_Sink, "Cubeb stream {} reported an error (device lost?), reopening it",
                    impl->name);
        impl->RequestReopen();
    }

    /// Main Cubeb context
    cubeb* ctx{};
    /// Device ids chosen in the settings, null for the system default
    cubeb_devid output_device{};
    cubeb_devid input_device{};
    /// Parameters the backend was opened with, reused when it is reopened
    cubeb_stream_params params{};
    u32 minimum_latency{};
    /// Cubeb stream backend, replaced by the recovery thread after its device is lost
    std::atomic<cubeb_stream*> stream_backend{};
    /// Serializes Start, Stop, Finalize and the backend swap
    std::mutex backend_mutex;
    /// Steady clock time of the last data callback
    std::atomic<s64> last_callback_ns{};
    std::mutex recovery_mutex;
    std::condition_variable_any recovery_cv;
    bool reopen_requested{};
    u32 reopen_count{};
#ifdef _WIN32
    /// Result of this stream's COM initialization, balanced only when it succeeded
    HRESULT com_init_result{};
#endif
    std::jthread recovery_thread;
};

/// Resolve enabled input and output devices independently, using defaults when unspecified.
CubebSink::CubebSink(std::string_view target_device_name) {
    // Cubeb requires COM to be initialized on the thread calling cubeb_init on Windows
#ifdef _WIN32
    com_init_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif

    if (cubeb_init(&ctx, "Lichii", nullptr) != CUBEB_OK) {
        LOG_CRITICAL(Audio_Sink, "cubeb_init failed");
        return;
    }

    if (target_device_name != auto_device_name && !target_device_name.empty()) {
        cubeb_device_collection collection;
        if (cubeb_enumerate_devices(ctx, static_cast<cubeb_device_type>(
                                            CUBEB_DEVICE_TYPE_INPUT | CUBEB_DEVICE_TYPE_OUTPUT),
                                    &collection) != CUBEB_OK) {
            LOG_WARNING(Audio_Sink, "Audio device enumeration not supported");
        } else {
            for (size_t i = 0; i < collection.count; ++i) {
                const auto& device = collection.device[i];
                if (!device.friendly_name || target_device_name != device.friendly_name ||
                    device.state != CUBEB_DEVICE_STATE_ENABLED) {
                    continue;
                }
                if (device.type & CUBEB_DEVICE_TYPE_INPUT) {
                    input_device = device.devid;
                }
                if (device.type & CUBEB_DEVICE_TYPE_OUTPUT) {
                    output_device = device.devid;
                }
            }
            cubeb_device_collection_destroy(ctx, &collection);
        }
    }

    cubeb_get_max_channel_count(ctx, &device_channels);
    device_channels = device_channels >= 6U ? 6U : 2U;
}

CubebSink::~CubebSink() {
    if (!ctx) {
        return;
    }

    for (auto& sink_stream : sink_streams) {
        sink_stream.reset();
    }

    cubeb_destroy(ctx);

#ifdef _WIN32
    if (SUCCEEDED(com_init_result)) {
        CoUninitialize();
    }
#endif
}

/// Open a unidirectional stream with only its matching device ID and channel layout.
SinkStream* CubebSink::AcquireSinkStream(Core::System& system, u32 system_channels_,
                                         const std::string& name, StreamType type) {
    system_channels = system_channels_;
    SinkStreamPtr& stream = sink_streams.emplace_back(std::make_unique<CubebSinkStream>(
        ctx, type == StreamType::In ? 2U : device_channels, system_channels,
        type == StreamType::In ? nullptr : output_device,
        type == StreamType::In ? input_device : nullptr, name, type, system));
    stream->SetDeviceVolume(device_volume);

    return stream.get();
}

void CubebSink::CloseStream(SinkStream* stream) {
    for (size_t i = 0; i < sink_streams.size(); i++) {
        if (sink_streams[i].get() == stream) {
            sink_streams[i].reset();
            sink_streams.erase(sink_streams.begin() + i);
            break;
        }
    }
}

void CubebSink::CloseStreams() {
    sink_streams.clear();
}

f32 CubebSink::GetDeviceVolume() const {
    return device_volume;
}

void CubebSink::SetDeviceVolume(f32 volume) {
    device_volume = volume;
    for (auto& stream : sink_streams) {
        stream->SetDeviceVolume(volume);
    }
}

void CubebSink::SetSystemVolume(f32 volume) {
    for (auto& stream : sink_streams) {
        stream->SetSystemVolume(volume);
    }
}

std::vector<std::string> ListCubebSinkDevices(bool capture) {
    std::vector<std::string> device_list;
    cubeb* ctx;

#ifdef _WIN32
    auto com_init_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif

    if (cubeb_init(&ctx, "Lichii Device Enumerator", nullptr) != CUBEB_OK) {
        LOG_CRITICAL(Audio_Sink, "cubeb_init failed");
        return {};
    }

#ifdef _WIN32
    if (SUCCEEDED(com_init_result)) {
        CoUninitialize();
    }
#endif

    auto type{capture ? CUBEB_DEVICE_TYPE_INPUT : CUBEB_DEVICE_TYPE_OUTPUT};
    cubeb_device_collection collection;
    if (cubeb_enumerate_devices(ctx, type, &collection) != CUBEB_OK) {
        LOG_WARNING(Audio_Sink, "Audio output device enumeration not supported");
    } else {
        for (std::size_t i = 0; i < collection.count; i++) {
            const cubeb_device_info& device = collection.device[i];
            if (device.friendly_name && device.friendly_name[0] != '\0' &&
                device.state == CUBEB_DEVICE_STATE_ENABLED) {
                device_list.emplace_back(device.friendly_name);
            }
        }
        cubeb_device_collection_destroy(ctx, &collection);
    }

    cubeb_destroy(ctx);
    return device_list;
}

/* REVERSION TO 3833 - function GetCubebLatency REINTRODUCED FROM 3833 - DIABLO 3 FIX */
u32 GetCubebLatency() {
    cubeb* ctx;

#ifdef _WIN32
    auto com_init_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif

    // Init cubeb
    if (cubeb_init(&ctx, "Lichii Latency Getter", nullptr) != CUBEB_OK) {
        LOG_CRITICAL(Audio_Sink, "cubeb_init failed");
        // Return a large latency so we choose SDL instead.
        return 10000u;
    }

#ifdef _WIN32
    if (SUCCEEDED(com_init_result)) {
        CoUninitialize();
    }
#endif

    // Get min latency
    cubeb_stream_params params{};
    params.rate = TargetSampleRate;
    params.channels = 2;
    params.format = CUBEB_SAMPLE_S16LE;
    params.prefs = CUBEB_STREAM_PREF_NONE;
    params.layout = CUBEB_LAYOUT_STEREO;

    u32 latency{0};
    const auto latency_error = cubeb_get_min_latency(ctx, &params, &latency);
    if (latency_error != CUBEB_OK) {
        LOG_CRITICAL(Audio_Sink, "Error getting minimum latency, error: {}", latency_error);
        latency = TargetSampleCount * 2;
    }
    latency = (std::max)(latency, TargetSampleCount * 2);
    cubeb_destroy(ctx);
    return latency;
}

// REVERTED back to 3833 - Below namespace section and function IsCubebSuitable() removed, reverting to GetCubebLatency() above. - DIABLO 3 FIX
/*
namespace {
static long TmpDataCallback(cubeb_stream*, void*, const void*, void*, long) {
    return TargetSampleCount;
}
static void TmpStateCallback(cubeb_stream*, void*, cubeb_state) {}
} // namespace

bool IsCubebSuitable() {
#if !defined(HAVE_CUBEB)
    return false;
#else
    cubeb* ctx{nullptr};

#ifdef _WIN32
    auto com_init_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif

    // Init cubeb
    if (cubeb_init(&ctx, "Lichii Latency Getter", nullptr) != CUBEB_OK) {
        LOG_ERROR(Audio_Sink, "Cubeb failed to init, it is not suitable.");
        return false;
    }

    SCOPE_EXIT {
        cubeb_destroy(ctx);
    };

#ifdef _WIN32
    if (SUCCEEDED(com_init_result)) {
        CoUninitialize();
    }
#endif

    // Get min latency
    cubeb_stream_params params{};
    params.rate = TargetSampleRate;
    params.channels = 2;
    params.format = CUBEB_SAMPLE_S16LE;
    params.prefs = CUBEB_STREAM_PREF_NONE;
    params.layout = CUBEB_LAYOUT_STEREO;

    u32 latency{0};
    const auto latency_error = cubeb_get_min_latency(ctx, &params, &latency);
    if (latency_error != CUBEB_OK) {
        LOG_ERROR(Audio_Sink, "Cubeb could not get min latency, it is not suitable.");
        return false;
    }
    latency = (std::max)(latency, TargetSampleCount * 2);

    // Test opening a device with standard parameters
    cubeb_devid output_device{0};
    cubeb_devid input_device{0};
    std::string name{"Lichii test"};
    cubeb_stream* stream{nullptr};

    if (cubeb_stream_init(ctx, &stream, name.c_str(), input_device, nullptr, output_device, &params,
                          latency, &TmpDataCallback, &TmpStateCallback, nullptr) != CUBEB_OK) {
        LOG_CRITICAL(Audio_Sink, "Cubeb could not open a device, it is not suitable.");
        return false;
    }

    cubeb_stream_stop(stream);
    cubeb_stream_destroy(stream);
    return true;
#endif
}
*/

} // namespace AudioCore::Sink
