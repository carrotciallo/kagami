// SPDX-License-Identifier: Apache-2.0
#include "audio_devices.hpp"
#include "shared_library.hpp"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace kagami::platform {
namespace {

struct PipeWire {
    SharedLibrary library{dlopen("libpipewire-0.3.so.0", RTLD_NOW | RTLD_LOCAL)};
    decltype(&pw_init) init = nullptr;
    decltype(&pw_properties_new) propertiesNew = nullptr;
    decltype(&pw_thread_loop_new) loopNew = nullptr;
    decltype(&pw_thread_loop_destroy) loopDestroy = nullptr;
    decltype(&pw_thread_loop_get_loop) loopGet = nullptr;
    decltype(&pw_thread_loop_start) loopStart = nullptr;
    decltype(&pw_thread_loop_stop) loopStop = nullptr;
    decltype(&pw_stream_new_simple) streamNew = nullptr;
    decltype(&pw_stream_connect) streamConnect = nullptr;
    decltype(&pw_stream_destroy) streamDestroy = nullptr;
    decltype(&pw_stream_dequeue_buffer) dequeue = nullptr;
    decltype(&pw_stream_queue_buffer) queue = nullptr;

    [[nodiscard]] bool load() noexcept {
        return library != nullptr && resolve(library, init, "pw_init") &&
               resolve(library, propertiesNew, "pw_properties_new") &&
               resolve(library, loopNew, "pw_thread_loop_new") &&
               resolve(library, loopDestroy, "pw_thread_loop_destroy") &&
               resolve(library, loopGet, "pw_thread_loop_get_loop") &&
               resolve(library, loopStart, "pw_thread_loop_start") &&
               resolve(library, loopStop, "pw_thread_loop_stop") &&
               resolve(library, streamNew, "pw_stream_new_simple") &&
               resolve(library, streamConnect, "pw_stream_connect") &&
               resolve(library, streamDestroy, "pw_stream_destroy") &&
               resolve(library, dequeue, "pw_stream_dequeue_buffer") &&
               resolve(library, queue, "pw_stream_queue_buffer");
    }
};

/// What the callbacks see. PipeWire calls onProcess on its real-time thread.
struct Playback {
    Playback(const PipeWire& pipeWire, AudioFeed& audioFeed) : api(pipeWire), feed(audioFeed) {}

    const PipeWire& api;
    AudioFeed& feed;
    pw_stream* stream = nullptr;
    std::atomic<std::uint64_t> blocks = 0;
    std::mutex stateMutex;
    std::condition_variable_any stateChanged;
    bool lost = false; // guarded by stateMutex; never read or written by onProcess
};

void onProcess(void* data) {
    auto& playback = *static_cast<Playback*>(data);
    pw_buffer* buffer = playback.api.dequeue(playback.stream);
    if (buffer == nullptr) {
        playback.feed.reportUnderrun();
        return;
    }
    constexpr std::uint32_t kStride = 2 * sizeof(float);
    const spa_data& plane = *buffer->buffer->datas;
    std::uint64_t frames = plane.maxsize / kStride;
    if (buffer->requested != 0) {
        frames = std::min(frames, buffer->requested);
    }
    const std::span samples(static_cast<float*>(plane.data), frames * 2);
    playback.feed.render(AudioBackend::PipeWire, samples);
    plane.chunk->offset = 0;
    plane.chunk->stride = kStride;
    plane.chunk->size = static_cast<std::uint32_t>(frames * kStride);
    playback.api.queue(playback.stream, buffer);
    playback.blocks.fetch_add(1, std::memory_order_relaxed);
}

void onState(void* data, pw_stream_state /*old*/, pw_stream_state state, const char* /*error*/) {
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
        auto& playback = *static_cast<Playback*>(data);
        {
            const std::scoped_lock lock(playback.stateMutex);
            playback.lost = true;
        }
        playback.stateChanged.notify_one();
    }
}

/// Until `stop`, an error, or no call for kAudioDeviceTimeout.
void waitWhilePlaying(Playback& playback, const std::stop_token& stop) {
    // No PipeWire calls while holding this mutex: loopStop joins callbacks after we return.
    std::unique_lock lock(playback.stateMutex);
    bool playing = true;
    while (playing) {
        const std::uint64_t seen = playback.blocks.load(std::memory_order_relaxed);
        playback.stateChanged.wait_for(lock, stop, kAudioDeviceTimeout,
                                       [&] { return playback.lost; });
        playing = !stop.stop_requested() && !playback.lost &&
                  playback.blocks.load(std::memory_order_relaxed) != seen;
    }
}

} // namespace

bool playPipeWire(AudioFeed& feed, const std::stop_token& stop) {
    // Never unloaded: pw_init() is meant to run once per process.
    static const std::unique_ptr<PipeWire> kApi = [] {
        auto api = std::make_unique<PipeWire>();
        if (!api->load()) {
            return std::unique_ptr<PipeWire>();
        }
        api->init(nullptr, nullptr);
        return api;
    }();
    if (kApi == nullptr) {
        return false;
    }
    const PipeWire& api = *kApi;
    const std::unique_ptr<pw_thread_loop, decltype(api.loopDestroy)> loop(
        api.loopNew("kagami-audio", nullptr), api.loopDestroy);
    if (loop == nullptr) {
        return false;
    }
    static constexpr pw_stream_events kEvents{
        .version = PW_VERSION_STREAM_EVENTS, .state_changed = onState, .process = onProcess};
    Playback playback(api, feed);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): PipeWire's interface
    pw_properties* properties =
        api.propertiesNew(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
                          PW_KEY_MEDIA_ROLE, "Game", PW_KEY_NODE_LATENCY, "256/48000", nullptr);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    playback.stream =
        api.streamNew(api.loopGet(loop.get()), "Kagami", properties, &kEvents, &playback);
    if (playback.stream == nullptr) {
        return false;
    }
    std::array<std::uint8_t, 1024> storage{};
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, storage.data(), storage.size());
    spa_audio_info_raw format{};
    format.format = SPA_AUDIO_FORMAT_F32;
    format.rate = kAudioSampleRate;
    format.channels = 2;
    format.position[0] = SPA_AUDIO_CHANNEL_FL;
    format.position[1] = SPA_AUDIO_CHANNEL_FR;
    std::array<const spa_pod*, 1> parameters{
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &format)};
    // NOLINTBEGIN(clang-analyzer-optin.core.EnumCastOutOfRange,bugprone-signed-bitwise): C flags
    constexpr auto kFlags = static_cast<pw_stream_flags>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);
    // NOLINTEND(clang-analyzer-optin.core.EnumCastOutOfRange,bugprone-signed-bitwise)
    if (api.streamConnect(playback.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, kFlags,
                          parameters.data(), parameters.size()) == 0 &&
        api.loopStart(loop.get()) == 0) {
        waitWhilePlaying(playback, stop);
    }
    api.loopStop(loop.get());
    api.streamDestroy(playback.stream);
    return playback.blocks.load(std::memory_order_relaxed) > 0;
}

} // namespace kagami::platform
