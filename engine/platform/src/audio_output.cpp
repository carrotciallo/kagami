// SPDX-License-Identifier: Apache-2.0
#include "audio_devices.hpp"

#include <array>
#include <thread>

namespace kagami::platform {
namespace {

/// Whether a device played.
[[nodiscard]] bool playDevice(AudioFeed& feed, const std::stop_token& stop) {
#ifdef _WIN32
    return playWasapi(feed, stop);
#else
    return playPipeWire(feed, stop) || playAlsa(feed, stop);
#endif
}

/// Discards frames at the pace of the clock, in blocks of 20 ms.
void playNull(AudioFeed& feed, const std::stop_token& stop, std::chrono::milliseconds duration) {
    using Clock = std::chrono::steady_clock;
    constexpr std::chrono::milliseconds kBlock{20};
    std::array<float, std::size_t{2} * kAudioSampleRate / 50> block{};
    const Clock::time_point end = Clock::now() + duration;
    for (Clock::time_point next = Clock::now(); next < end && !stop.stop_requested();) {
        feed.render(AudioBackend::Null, block);
        next += kBlock;
        // After a long suspension the time that passed is not made up for.
        next = std::max(next, Clock::now() - (4 * kBlock));
        std::this_thread::sleep_until(next);
    }
}

void run(AudioFeed& feed, const std::stop_token& stop, bool device) {
    constexpr std::chrono::milliseconds kRetry{2000};
    while (!stop.stop_requested()) {
        if (!device || !playDevice(feed, stop)) {
            playNull(feed, stop, kRetry);
        }
    }
}

} // namespace

std::string_view toString(AudioBackend backend) noexcept {
    switch (backend) {
    case AudioBackend::Null:
        return "null";
    case AudioBackend::PipeWire:
        return "PipeWire";
    case AudioBackend::Alsa:
        return "ALSA";
    case AudioBackend::Wasapi:
        return "WASAPI";
    }
    return "invalid";
}

struct AudioOutput::Impl {
    Impl(const AudioOutputDesc& desc, AudioRender render)
        : feed(std::move(render)),
          thread([this, device = desc.device](const std::stop_token& stop) {
              run(feed, stop, device);
          }) {}

    AudioFeed feed;
    std::jthread thread; ///< Opens devices and, for some of them, renders. Joined first.
};

AudioOutput::AudioOutput(const AudioOutputDesc& desc, AudioRender render)
    : impl_(std::make_unique<Impl>(desc, std::move(render))) {}
AudioOutput::~AudioOutput() = default;
AudioOutput::AudioOutput(AudioOutput&&) noexcept = default;
AudioOutput& AudioOutput::operator=(AudioOutput&&) noexcept = default;

AudioOutputStats AudioOutput::stats() const noexcept {
    return impl_->feed.stats();
}

} // namespace kagami::platform
