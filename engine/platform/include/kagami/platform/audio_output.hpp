// SPDX-License-Identifier: Apache-2.0
#pragma once

// Playback on the default device of the system (docs/audio.md §5).

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace kagami::platform {

enum class AudioBackend : std::uint8_t {
    Null, ///< Paced by the clock; the frames are discarded.
    PipeWire,
    Alsa,
    Wasapi,
};

[[nodiscard]] std::string_view toString(AudioBackend backend) noexcept;

/// Fills interleaved stereo frames at kAudioSampleRate. Called by one real-time thread at a time:
/// it must not allocate, lock, wait or throw.
using AudioRender = std::function<void(std::span<float> interleaved)>;

inline constexpr std::uint32_t kAudioSampleRate = 48000;

struct AudioOutputDesc {
    /// Whether to look for a device at all; tests and headless runs do not.
    bool device = true;
};

struct AudioOutputStats {
    AudioBackend backend = AudioBackend::Null; ///< The one that asked for frames last.
    std::uint64_t frames = 0;
    /// Blocks that took longer to render than to play, and gaps that the device reported.
    std::uint64_t underruns = 0;
};

/// Calls `render` from now until it is destroyed: for a device, or for the null output while there
/// is none. A device that is lost or replaced as the default is reopened.
class AudioOutput {
public:
    AudioOutput(const AudioOutputDesc& desc, AudioRender render);
    /// Returns after the last call of `render`.
    ~AudioOutput();
    AudioOutput(AudioOutput&&) noexcept;
    AudioOutput& operator=(AudioOutput&&) noexcept;
    AudioOutput(const AudioOutput&) = delete;
    AudioOutput& operator=(const AudioOutput&) = delete;

    [[nodiscard]] AudioOutputStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::platform
