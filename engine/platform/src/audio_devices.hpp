// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/audio_output.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <span>
#include <stop_token>
#include <utility>

namespace kagami::platform {

/// Frames that a device should ask for at a time.
inline constexpr std::uint32_t kAudioPeriodFrames = 256;
/// A device that asks for no frames for this long is lost.
inline constexpr std::chrono::milliseconds kAudioDeviceTimeout{2000};

/// The callback with its counters. One thread renders at a time.
class AudioFeed {
public:
    explicit AudioFeed(AudioRender render) : render_(std::move(render)) {}

    void render(AudioBackend backend, std::span<float> interleaved) noexcept {
        const auto start = std::chrono::steady_clock::now();
        render_(interleaved);
        const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - start;
        const std::uint64_t frames = interleaved.size() / 2;
        backend_.store(backend, std::memory_order_relaxed);
        frames_.fetch_add(frames, std::memory_order_relaxed);
        if (spent.count() * kAudioSampleRate > static_cast<double>(frames)) {
            reportUnderrun();
        }
    }
    void reportUnderrun() noexcept { underruns_.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] AudioOutputStats stats() const noexcept {
        return {.backend = backend_.load(std::memory_order_relaxed),
                .frames = frames_.load(std::memory_order_relaxed),
                .underruns = underruns_.load(std::memory_order_relaxed)};
    }

private:
    AudioRender render_;
    std::atomic<AudioBackend> backend_ = AudioBackend::Null;
    std::atomic<std::uint64_t> frames_ = 0;
    std::atomic<std::uint64_t> underruns_ = 0;
};

// Each plays on the default device until `stop` or until the device is lost. False when it could
// not play at all.
#ifdef _WIN32
[[nodiscard]] bool playWasapi(AudioFeed& feed, const std::stop_token& stop);
#else
[[nodiscard]] bool playPipeWire(AudioFeed& feed, const std::stop_token& stop);
[[nodiscard]] bool playAlsa(AudioFeed& feed, const std::stop_token& stop);
#endif

} // namespace kagami::platform
