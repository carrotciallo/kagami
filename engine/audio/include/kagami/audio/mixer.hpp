// SPDX-License-Identifier: Apache-2.0
#pragma once

// The audio mixer (docs/audio.md §3, §4): voices, HRTF, reverb and limiter. One thread controls it,
// the audio thread calls render(); the two share only lock-free queues.

#include <kagami/audio/sound.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kagami::audio {

/// The mixer works in blocks of this many frames.
inline constexpr std::uint32_t kBlockFrames = 256;
inline constexpr std::uint32_t kMaxVoices = 64;
/// Below 800 Hz, 800 Hz to 8 kHz, above.
inline constexpr std::uint32_t kBands = 3;
/// About 1.5 s.
inline constexpr std::uint32_t kMaxReverbFrames = 288 * kBlockFrames;
inline constexpr float kMinPitch = 0.25F;
inline constexpr float kMaxPitch = 4.0F;

/// What may change while a voice plays. All values finite.
struct VoiceParams {
    float gain = 1.0F;  ///< Linear.
    float pitch = 1.0F; ///< Playback rate, in [kMinPitch, kMaxPitch].
    /// Spatial voices only, from here on. The listener's frame, metres: +X right, +Y up, -Z
    /// forward.
    Vec3 position;
    float minDistance = 1.0F; ///< Above 0. Closer sources do not get louder.
    /// Amplitude the direct path keeps per band: occlusion and transmission.
    std::array<float, kBands> bandGains{1.0F, 1.0F, 1.0F};
    float reverbSend = 0.0F; ///< Amplitude into the reverb, independent of the distance.
};

struct PlayDesc {
    double startSeconds = 0.0; ///< At least 0; wraps when looping.
    bool loop = false;
    bool spatial = true;
};

struct VoiceStart {
    std::shared_ptr<const Sound> sound;
    PlayDesc desc;
    VoiceParams params;
};

/// Never reused.
enum class VoiceId : std::uint64_t {};

class Mixer {
public:
    /// `hrtf`: a .khrtf, read before this returns.
    [[nodiscard]] static Result<Mixer> create(std::span<const std::byte> hrtf);
    /// The audio thread must have stopped calling render().
    ~Mixer();
    Mixer(Mixer&&) noexcept;
    Mixer& operator=(Mixer&&) noexcept;
    Mixer(const Mixer&) = delete;
    Mixer& operator=(const Mixer&) = delete;

    // Control side: one thread.

    /// A voice that starts in the middle of an Opus sound is silent for up to four blocks and
    /// starts that much late: its decoder needs the packets before. Fails when every voice is in
    /// use. A voice is free again once the audio thread ended it.
    [[nodiscard]] Result<VoiceId> play(std::shared_ptr<const Sound> sound, const PlayDesc& desc,
                                       const VoiceParams& params);
    /// Voices that begin in the same block: looping sounds of one length and format stay in phase.
    /// Fails without a change when there are not enough voices.
    [[nodiscard]] Result<std::vector<VoiceId>> play(std::span<const VoiceStart> starts);
    /// No effect on a voice that ended.
    void set(VoiceId voice, const VoiceParams& params);
    /// Fades the voice out within a block.
    void stop(VoiceId voice);
    /// Whether the audio thread still plays it, a fading one included.
    [[nodiscard]] bool playing(VoiceId voice);
    /// Where it reads its sound, in seconds. Not wrapped: it keeps growing over the loops, from the
    /// wrapped start. None once it ended.
    [[nodiscard]] std::optional<double> position(VoiceId voice);
    /// The impulse response of the reverb, cut to kMaxReverbFrames; empty ones silence it. False
    /// while the audio thread has not taken the previous one: try again later. Takes about as long
    /// as rendering a block; may run beside the other control functions, not beside itself.
    [[nodiscard]] bool setReverb(std::span<const float> left, std::span<const float> right);

    // Audio thread: no allocation, no lock.

    /// Writes interleaved stereo frames; the size must be even.
    void render(std::span<float> interleaved) noexcept;

private:
    struct Impl;
    explicit Mixer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::audio
