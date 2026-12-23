// SPDX-License-Identifier: Apache-2.0
#include "audio_devices.hpp"
#include "shared_library.hpp"

#include <alsa/asoundlib.h>
#include <pthread.h>
#include <sched.h>

#include <array>
#include <cerrno>

namespace kagami::platform {
namespace {

struct Alsa {
    SharedLibrary library{dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL)};
    decltype(&snd_lib_error_set_handler) setErrorHandler = nullptr;
    decltype(&snd_pcm_open) open = nullptr;
    decltype(&snd_pcm_close) close = nullptr;
    decltype(&snd_pcm_set_params) setParams = nullptr;
    decltype(&snd_pcm_wait) wait = nullptr;
    decltype(&snd_pcm_writei) write = nullptr;
    decltype(&snd_pcm_recover) recover = nullptr;

    [[nodiscard]] bool load() noexcept {
        return library != nullptr &&
               resolve(library, setErrorHandler, "snd_lib_error_set_handler") &&
               resolve(library, open, "snd_pcm_open") && resolve(library, close, "snd_pcm_close") &&
               resolve(library, setParams, "snd_pcm_set_params") &&
               resolve(library, wait, "snd_pcm_wait") &&
               resolve(library, write, "snd_pcm_writei") &&
               resolve(library, recover, "snd_pcm_recover");
    }
};

/// Machines without a sound card would get lines on stderr at every attempt.
// NOLINTBEGIN(cert-dcl50-cpp,modernize-avoid-variadic-functions): the type that ALSA wants
void ignoreError(const char* /*file*/, int /*line*/, const char* /*function*/, int /*error*/,
                 const char* /*format*/, ...) {}
// NOLINTEND(cert-dcl50-cpp,modernize-avoid-variadic-functions)

} // namespace

bool playAlsa(AudioFeed& feed, const std::stop_token& stop) {
    Alsa alsa;
    if (!alsa.load()) {
        return false;
    }
    alsa.setErrorHandler(ignoreError);
    snd_pcm_t* opened = nullptr;
    if (alsa.open(&opened, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) {
        return false;
    }
    const std::unique_ptr<snd_pcm_t, decltype(alsa.close)> pcm(opened, alsa.close);
    // PipeWire and PulseAudio plugins take 1024 frames at a time by default.
    constexpr unsigned int kLatencyMicroseconds = 50000;
    constexpr int kResample = 1;
    if (alsa.setParams(pcm.get(), SND_PCM_FORMAT_FLOAT, SND_PCM_ACCESS_RW_INTERLEAVED, 2,
                       kAudioSampleRate, kResample, kLatencyMicroseconds) < 0) {
        return false;
    }
    // Real-time priority where the user may have it. Without it the latency above still helps.
    const sched_param priority{.sched_priority = 10};
    static_cast<void>(pthread_setschedparam(pthread_self(), SCHED_FIFO, &priority));

    std::array<float, std::size_t{2} * kAudioPeriodFrames> block{};
    std::span<const float> unwritten;
    bool played = false;
    while (!stop.stop_requested()) {
        if (unwritten.empty()) {
            feed.render(AudioBackend::Alsa, block);
            unwritten = block;
        }
        const snd_pcm_sframes_t written =
            alsa.write(pcm.get(), unwritten.data(), unwritten.size() / 2);
        if (written > 0) {
            unwritten = unwritten.subspan(static_cast<std::size_t>(written) * 2);
            played = true;
        } else if (written == 0 || written == -EAGAIN) {
            if (alsa.wait(pcm.get(), static_cast<int>(kAudioDeviceTimeout.count())) == 0) {
                break;
            }
        } else {
            feed.reportUnderrun();
            if (alsa.recover(pcm.get(), static_cast<int>(written), 1) < 0) {
                break;
            }
        }
    }
    const sched_param normal{};
    static_cast<void>(pthread_setschedparam(pthread_self(), SCHED_OTHER, &normal));
    return played;
}

} // namespace kagami::platform
