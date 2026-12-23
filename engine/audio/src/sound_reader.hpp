// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/audio/sound.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct OpusDecoder;

namespace kagami::audio {

/// Reads a sound from front to back, over and over when it loops. Belongs to a voice: only the
/// constructor allocates.
class SoundReader {
public:
    /// The most that peek() gives.
    static constexpr std::uint32_t kMaxPeek = 1028;

    SoundReader();

    /// `sound` outlives its use; `frame` is at most its length.
    void start(const Sound& sound, std::uint64_t frame, bool loop) noexcept;
    /// Decodes at most one packet. False while more are needed before peek().
    [[nodiscard]] bool prepare() noexcept;
    /// `count` interleaved frames, the first of them the one before the current one. Silence
    /// surrounds the sound.
    [[nodiscard]] std::span<const float> peek(std::uint32_t count) noexcept;
    /// Moves the current frame by at most what the last peek() gave.
    void advance(std::uint32_t frames) noexcept;
    /// The current frame. Not wrapped.
    [[nodiscard]] std::uint64_t frame() const noexcept { return current_; }
    /// Whether the current frame is past the end.
    [[nodiscard]] bool ended() const noexcept { return !loop_ && current_ >= sound_->frames; }

private:
    [[nodiscard]] OpusDecoder* decoder() noexcept;
    /// Decodes the next packet to the end of the buffer.
    void decode(const OpusPackets& opus) noexcept;
    void append(std::uint32_t wanted) noexcept;

    const Sound* sound_ = nullptr;
    bool loop_ = false;
    std::uint64_t current_ = 0; ///< Not wrapped.
    std::uint64_t next_ = 0;    ///< The frame of the sound that follows the buffer.
    std::uint32_t packet_ = 0;
    std::uint32_t skip_ = 0; ///< Decoded frames to drop before next_.
    std::uint32_t size_ = 0; ///< Frames in the buffer.
    std::vector<float> buffer_;
    std::vector<std::max_align_t> decoder_;
};

} // namespace kagami::audio
